/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_attach_rctx.h. */
#include "agx_attach_rctx.h"

_Static_assert(AGX_DESC_MAX_RSLOT >= AGX_GPU_RCTX_SLOTS, "descriptor: render slots");
_Static_assert(AGX_DESC_MAX_RSLOT >= AGX_RND_S6_SLOTS, "descriptor: one record per range-6 window");
_Static_assert(sizeof(((struct agx_desc_rslot *)0)->mir) / sizeof(struct agx_desc_rmir) >= AGX_UAT_ROOT_ENTRIES, "descriptor: a mirror record per root entry");
_Static_assert(sizeof(struct agx_desc) <= 16384, "descriptor: one 16 KiB page");
_Static_assert(AGX_RB_COUNT <= AGX_DESC_RSLOT_RB, "descriptor: render buffers of a slot record");
_Static_assert(3u * (AGX_DESC_MAX_RB - AGX_DESC_RSLOT_RB) >= AGX_DESC_RSLOT_RB + 1u, "descriptor: a kept-block address per render buffer and the OUT buffer");
_Static_assert(sizeof(struct agx_desc_kva) == sizeof(struct agx_desc_buf), "descriptor: the kept-block addresses take the place of render buffer records");
_Static_assert(AGX_GPU_RCTX_SLOTS <= 32u, "pool: slot masks");

/* SLOTPARK2: the kept-block address of render buffer i (AGX_DESC_RSLOT_RB = the OUT buffer) */
static uint64_t *kva_of(struct agx_desc_rslot *o, unsigned i)
{
    return &o->kva[i / 3u].va[i % 3u];
}

static uint64_t kva_get(const struct agx_desc_rslot *o, unsigned i)
{
    return o->kva[i / 3u].va[i % 3u];
}

static void cap_buf(struct agx_desc_buf *o, const struct agx_ksm_buf *b)
{
    *o = (struct agx_desc_buf){0};
    if (b->va == NULL)
        return;
    o->pa = b->pa;
    o->fwva = b->fwva;
    o->gpu = b->gpu;
    o->bytes = b->bytes;
}

static uint32_t blk_crc(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t h = 0x811c9dc5u;

    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x01000193u;
    }
    return h;
}

static void *get(agx_os *os, uint64_t pa, uint64_t bytes);

/* the end of the pool the next instance resumes at and adopts below (agx_os_wdm_pool_enable: max(used, high)) */
static uint64_t desc_pool_end(const struct agx_desc *d)
{
    return d->pool_pa + (d->pool_high > d->pool_used ? d->pool_high : d->pool_used);
}

/* [pa, pa + bytes) inside [pool_pa, desc_pool_end): what the next instance's adopt_coherent will give back */
static _Bool in_desc_pool(const struct agx_desc *d, uint64_t pa, uint64_t bytes)
{
    const uint64_t end = desc_pool_end(d);

    return pa != 0 && pa >= d->pool_pa && pa <= end && bytes <= end - pa;
}

static unsigned rctx_parked(const struct agx_gpu_rctx_pool *p)
{
    unsigned want = 0;

    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS && k < AGX_DESC_MAX_RSLOT; k++)
        want += p->state[k] == AGX_RSLOT_PARKED;
    return want;
}

agx_status agx_desc_rctx_reserve(struct agx_gpu *g, const struct agx_gpu_rctx_pool *p, uint64_t *ext_pa)
{
    agx_os *os = g->dev.os;
    uint64_t pa = 0;
    void *x;

    if (*ext_pa != 0 && get(os, *ext_pa, sizeof(struct agx_desc_rslots)) == NULL) {
        agx_log(os, "agx: attach: the parked render slot block at pa 0x%llx of an earlier instance is not in this pool: a new one is made\n", (unsigned long long)*ext_pa);
        *ext_pa = 0; /* a descriptor whose block was dropped at the start: never reuse an address the pool does not cover */
    }
    if (*ext_pa != 0 || rctx_parked(p) == 0)
        return AGX_OK;
    x = agx_alloc_coherent(os, sizeof(struct agx_desc_rslots), AGX_UAT_PAGE, &pa);
    if (x == NULL) {
        agx_log(os, "agx: attach: the block for the parked render slots could not be made: %u parked slot(s) will not be carried over\n", rctx_parked(p));
        return AGX_ENOMEM;
    }
    *ext_pa = pa;
    return AGX_OK;
}

uint64_t agx_desc_pool_resume(const struct agx_desc *d)
{
    uint64_t used = d->pool_high > d->pool_used ? d->pool_high : d->pool_used;

    /* M2-PREP 41: the int-002 driver allocated the slot block AFTER the descriptor's pool fields were read, so the block lies just past the recorded end. Resuming above it keeps the next
     * allocation from overwriting it and lets its checksum decide whether it is still whole. */
    if (d->rslot_pa > d->pool_pa && d->rslot_bytes != 0 && d->rslot_pa - d->pool_pa <= d->pool_bytes && d->rslot_bytes <= d->pool_bytes - (d->rslot_pa - d->pool_pa) &&
        d->rslot_pa - d->pool_pa + d->rslot_bytes > used)
        used = d->rslot_pa - d->pool_pa + d->rslot_bytes;
    return used;
}

/* SLOTPARK (P9HANG round 24): a block outside the descriptor's pool that the OS layer maps for the whole boot (a WDDM pool-overflow block: never freed, it survives the driver).
 * The next instance views it, so a slot whose heap or big buffers overflowed is carried like the others: before, such a slot (every slot from the 4th on in a DM3 desktop) was not
 * carried, kept its firmware registration and was quarantined by every later instance of the boot.
 * SLOTPARK2 (round 27): the view is taken by the CPU address this instance uses (adopt_kept_va: the address translates to the PA page by page), recorded in the slot record for the
 * next instance. The PA-only lookup (adopt_kept) stays the fallback for a record without the address; on the M5 it refused every overflow block (agx-int-173: slots 3..10 lost). */
static void *kept_view(agx_os *os, uint64_t va, uint64_t pa, uint64_t bytes)
{
    void *v = NULL;

    if (pa == 0 || bytes == 0)
        return NULL;
    if (va != 0 && os->adopt_kept_va != NULL)
        v = os->adopt_kept_va(os, va, pa, (size_t)bytes);
    if (v == NULL && os->adopt_kept != NULL)
        v = os->adopt_kept(os, pa, (size_t)bytes);
    return v;
}

/* every page a parked slot names that the next instance adopts: the first one it cannot reach (outside the descriptor's pool and not a kept block), or NULL. The table pages and the leaf
 * mirrors must be in the pool (one page each: the overflow never takes them). A kept block's CPU address (rb[i] for render buffer i, u->out_va) goes into o's kva records. */
static const char *cap_outside(agx_os *os, const struct agx_desc *d, struct agx_desc_rslot *o, const struct agx_ksm_uctx *u, void *const *rb, uint64_t *bad)
{
    *bad = o->uat_root_pa;
    if (!in_desc_pool(d, o->uat_root_pa, AGX_UAT_PAGE))
        return "user root table";
    for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
        const uint64_t e = u->uat.root[0] != NULL ? u->uat.root[0][t] : 0;

        if (!(e & 1))
            continue;
        *bad = e & AGX_UAT_PA_MASK;
        if (!in_desc_pool(d, *bad, AGX_UAT_PAGE))
            return "user PDE table";
        for (unsigned k = 0; u->uat.pde[0][t] != NULL && k < AGX_UAT_TABLE_ENTRIES; k++) {
            const uint64_t pe = u->uat.pde[0][t][k];

            *bad = pe & AGX_UAT_PA_MASK;
            if ((pe & 1) && !in_desc_pool(d, *bad, AGX_UAT_PAGE))
                return "user leaf table";
        }
    }
    for (unsigned i = 0; i < o->n_mirror && i < AGX_UAT_ROOT_ENTRIES; i++) {
        *bad = o->mir[i].pa;
        if (!in_desc_pool(d, *bad, AGX_UAT_PAGE))
            return "leaf mirror page";
    }
    *bad = o->out_pa;
    if (o->out_pa != 0 && !in_desc_pool(d, o->out_pa, o->out_bytes)) {
        if (o->no_out || kept_view(os, (uint64_t)(uintptr_t)u->out_va, o->out_pa, o->out_bytes) == NULL)
            return "OUT buffer";
        *kva_of(o, AGX_DESC_RSLOT_RB) = (uint64_t)(uintptr_t)u->out_va;
    }
    for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
        *bad = o->b[i].pa;
        if (o->b[i].pa == 0 || in_desc_pool(d, o->b[i].pa, o->b[i].bytes))
            continue;
        if (o->b[i].fwva == 0 || kept_view(os, (uint64_t)(uintptr_t)rb[i], o->b[i].pa, o->b[i].bytes) == NULL)
            return "render buffer";
        *kva_of(o, i) = (uint64_t)(uintptr_t)rb[i];
    }
    *bad = 0;
    return NULL;
}

unsigned agx_desc_capture_rctx(struct agx_desc *d, struct agx_gpu *g, struct agx_gpu_rctx_pool *p, uint64_t *ext_pa)
{
    agx_os *os = g->dev.os;
    struct agx_desc_rslots *x = NULL;
    unsigned n = 0;
    const unsigned want = rctx_parked(p);

    d->rslot_pa = 0;
    d->rslot_bytes = d->rslot_n = d->rslot_crc = d->rslot_pad = 0;
    p->carried = 0;
    if (want == 0 && *ext_pa == 0)
        return 0; /* nothing to carry and no block made: nothing allocated */
    if (*ext_pa == 0) {
        agx_log(os, "agx: attach: %u parked render slot(s) but no slot block was reserved before the descriptor (agx_desc_rctx_reserve): not carried over\n", want);
        return 0;
    }
    if (!in_desc_pool(d, *ext_pa, sizeof *x)) {
        /* a block past the pool end the descriptor records is not adopted by the next instance, and its allocator overwrites it (M2-PREP 41) */
        agx_log(os, "agx: attach: the parked render slot block at pa 0x%llx +0x%llx is outside the descriptor's pool [0x%llx, 0x%llx): %u parked slot(s) are not carried over\n", (unsigned long long)*ext_pa,
                (unsigned long long)sizeof *x, (unsigned long long)d->pool_pa, (unsigned long long)desc_pool_end(d), want);
        return 0;
    }
    x = get(os, *ext_pa, sizeof *x);
    if (x == NULL) {
        agx_log(os, "agx: attach: the parked render slot block at pa 0x%llx is not in this instance's pool: %u parked slot(s) are not carried over\n", (unsigned long long)*ext_pa, want);
        return 0;
    }
    {
        uint8_t *z = (uint8_t *)x;

        for (size_t i = 0; i < sizeof *x; i++)
            z[i] = 0;
    }
    x->magic = AGX_DESC_RSLOTS_MAGIC;
    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS && k < AGX_DESC_MAX_RSLOT; k++) {
        const struct agx_gpu_rctx *rc = &p->rc[k];
        const struct agx_ksm_uctx *u;
        struct agx_desc_rslot *o = &x->s[k];

        if (p->state[k] == AGX_RSLOT_FREE)
            continue;
        if (p->state[k] == AGX_RSLOT_BROKEN && rc->ctx == 0) {
            /* quarantined by this instance (made by an earlier one and not carried, P9HANG round 27: the 173 re-capture printed these as if this instance had lost them) */
            agx_log(os, "agx: attach: render slot %u is quarantined (made by an earlier instance of this boot and not carried, or a failed create): not carried over\n", k);
            continue;
        }
        if (p->state[k] != AGX_RSLOT_PARKED || !rc->parked || !rc->rnd.allocated || rc->ctx == 0 || rc->ctx > AGX_GPU_UCTX_N) {
            agx_log(os, "agx: attach: render slot %u (state %u, ctx %u) is not parked: not carried over, its firmware channels stay registered (the next driver cannot use the slot)\n", k, (unsigned)p->state[k], rc->ctx);
            continue;
        }
        u = &g->uctx[rc->ctx - 1];
        if (!u->parked || u->uat.root_pa[0] == 0) {
            agx_log(os, "agx: attach: render slot %u (context %u): its user context is not parked: not carried over\n", k, rc->ctx);
            continue;
        }
        {
            unsigned nm = 0;
            _Bool ok = 1;

            for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
                if (u->uat.leaf[0][t] == NULL)
                    continue;
                o->mir[nm].top = t;
                o->mir[nm].pa = os->coherent_pa != NULL ? os->coherent_pa(os, u->uat.leaf[0][t]) : 0;
                if (o->mir[nm].pa == 0) {
                    ok = 0;
                    break;
                }
                nm++;
            }
            if (!ok) {
                agx_log(os, "agx: attach: render slot %u: a leaf mirror page is not in the pool: not carried over\n", k);
                *o = (struct agx_desc_rslot){0};
                continue;
            }
            o->n_mirror = nm;
        }
        o->used = 1;
        o->slot = rc->slot;
        o->ctx = rc->ctx;
        o->hwbuf = rc->hwbuf;
        o->owners = rc->owners;
        o->c0_mask = rc->rnd.c0_mask;
        o->c0_only = rc->rnd.c0_only;
        o->win6 = rc->rnd.win6;
        o->alias[0] = rc->rnd.pmb_alias;
        o->alias[1] = rc->rnd.rtm_alias;
        o->alias[2] = rc->rnd.pml_alias;
        o->alias[3] = rc->rnd.opb_alias;
        for (unsigned i = 0; i < AGX_RB_COUNT; i++)
            cap_buf(&o->b[i], &rc->rnd.b[i]);
        o->uat_root_pa = u->uat.root_pa[0];
        o->out_pa = u->out_pa;
        o->out_bytes = (uint32_t)g->ksm.b[AGX_KSM_B_OUT].bytes;
        o->mirror = u->mirror;
        o->no_out = u->no_out;
        {
            uint64_t bad = 0;
            void *rb[AGX_RB_COUNT];
            const char *what;

            for (unsigned i = 0; i < AGX_RB_COUNT; i++)
                rb[i] = rc->rnd.b[i].va;
            what = cap_outside(os, d, o, u, rb, &bad);

            if (what != NULL) {
                agx_log(os, "agx: attach: render slot %u: its %s at pa 0x%llx is outside the descriptor's pool [0x%llx, 0x%llx): not carried over\n", k, what, (unsigned long long)bad,
                        (unsigned long long)d->pool_pa, (unsigned long long)desc_pool_end(d));
                *o = (struct agx_desc_rslot){0};
                continue;
            }
        }
        n++;
        p->carried |= 1u << k;
    }
    x->n = n;
    d->rslot_pa = *ext_pa;
    d->rslot_bytes = (uint32_t)sizeof *x;
    d->rslot_n = n;
    d->rslot_crc = blk_crc(x, sizeof *x);
    agx_dcache_clean(os, x, sizeof *x);
    return n;
}

static void *get(agx_os *os, uint64_t pa, uint64_t bytes)
{
    return pa != 0 && bytes != 0 && os->adopt_coherent != NULL ? os->adopt_coherent(os, pa, (size_t)bytes) : NULL;
}

/* what an adopt could not reach: logged with the pool range by the caller */
struct adopt_miss {
    const char *what;
    uint64_t pa, bytes;
};

static void *mget(agx_os *os, uint64_t pa, uint64_t bytes, const char *what, struct adopt_miss *m)
{
    void *v = get(os, pa, bytes);

    if (v == NULL && m->what == NULL)
        *m = (struct adopt_miss){.what = what, .pa = pa, .bytes = bytes};
    return v;
}

/* the user context's tables: bank 0 from the surviving root, bank 1 is context 0's (as agx_uat_ctx_init made it); the CPU mirror of the leaf tables is the page the descriptor names (struct agx_desc_rmir: before the contexts task a new page was
 * allocated here at every attach, 16 KiB per root entry per parked slot, never freed) and filled from the PDE tables: the GPU's own tables are the truth. Nothing is allocated, so a failure leaves nothing to free. */
static agx_status adopt_user_uat(struct agx_uat *u, const struct agx_uat *base, agx_os *os, const struct agx_desc_rslot *o, struct adopt_miss *m)
{
    *u = (struct agx_uat){.os = os};
    u->winram_top = base->winram_top;
    u->root_pa[0] = o->uat_root_pa;
    u->root[0] = mget(os, o->uat_root_pa, AGX_UAT_PAGE, "user root table", m);
    u->root[1] = base->root[1];
    u->root_pa[1] = base->root_pa[1];
    u->map_phys = base->map_phys;
    u->unmap_phys = base->unmap_phys;
    if (u->root[0] == NULL)
        return AGX_EUNRESOLVED;
    if (u->root[1] == NULL) {
        *m = (struct adopt_miss){.what = "context 0 bank-1 root (not adopted)", .pa = base->root_pa[1], .bytes = AGX_UAT_PAGE};
        return AGX_EUNRESOLVED;
    }
    for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
        const uint64_t e = u->root[0][t];
        uint64_t **mir;
        uint64_t pa;

        if (!(e & 1))
            continue;
        u->pde[0][t] = mget(os, e & AGX_UAT_PA_MASK, AGX_UAT_PAGE, "user PDE table", m);
        if (u->pde[0][t] == NULL)
            return AGX_EUNRESOLVED;
        pa = 0;
        for (unsigned i = 0; i < o->n_mirror && i < AGX_UAT_ROOT_ENTRIES; i++)
            if (o->mir[i].top == t)
                pa = o->mir[i].pa;
        if (pa == 0) {
            *m = (struct adopt_miss){.what = "leaf mirror page (none recorded for this root entry)", .pa = 0, .bytes = AGX_UAT_PAGE};
            return AGX_EUNRESOLVED;
        }
        mir = mget(os, pa, AGX_UAT_PAGE, "leaf mirror page", m); /* the page the earlier instance made: adopted, not allocated again (the pool never gives memory back) */
        if (mir == NULL)
            return AGX_EUNRESOLVED;
        for (unsigned k = 0; k < AGX_UAT_TABLE_ENTRIES; k++) {
            const uint64_t pe = u->pde[0][t][k];

            /* a leaf the GPU tables name but the mirror could not hold would make the next map build a second leaf under the same PDE entry: refused instead */
            mir[k] = (pe & 1) ? mget(os, pe & AGX_UAT_PA_MASK, AGX_UAT_PAGE, "user leaf table", m) : NULL;
            if ((pe & 1) && mir[k] == NULL)
                return AGX_EUNRESOLVED;
        }
        u->leaf[0][t] = mir;
    }
    return AGX_OK;
}

/* SLOTPARK: a slot buffer outside the pool: the OS layer's view of a kept block, taken only when uat maps every page of [va, va + bytes) to the same page of [pa, pa + bytes), i.e. the
 * firmware's registration of the slot names this very memory (a stale or foreign PA is refused: the slot is then dropped and quarantined, as before) */
static void *kept_get(agx_os *os, struct agx_uat *uat, uint64_t va, uint64_t pa, uint64_t bytes, uint64_t kva)
{
    if (uat == NULL || va == 0 || pa == 0 || bytes == 0 || ((va | pa) & (AGX_UAT_PAGE - 1)) != 0)
        return NULL;
    for (uint64_t off = 0; off < bytes; off += AGX_UAT_PAGE)
        if (agx_uat_leaf_pa(uat, va + off) != ((pa + off) & AGX_UAT_PA_MASK))
            return NULL;
    return kept_view(os, kva, pa, bytes);
}

/* the next job number of the slot: the stamp words of its two queues carry the last values (a new stamp must never equal the word that is there: the done test compares for equality) */
static uint32_t stamp_job_n(const struct agx_gpu *g, unsigned slot)
{
    const volatile uint32_t *p = (const volatile uint32_t *)g->ksm.b[AGX_KSM_B_STAMP].va;
    uint32_t n = 0;

    if (p == NULL)
        return 0;
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t v = p[3 + 2 * slot + i];
        uint32_t m = 0;

        if (v >= 0x5a5a3000u && v - 0x5a5a3000u < 0x100000u)
            m = (v - 0x5a5a3000u) / 4u + 1u;
        else if (v >= 0x5a5a1000u && v - 0x5a5a1000u < 0x100000u)
            m = (v - 0x5a5a1000u) / 2u + 1u;
        if (m > n)
            n = m;
    }
    return n;
}

/* one parked slot k from its record; nothing is allocated (adopt_coherent views only), so a failure is undone by zeroing what was written */
static agx_status adopt_slot(const struct agx_desc_rslot *o, unsigned k, struct agx_gpu *g, struct agx_gpu_rctx_pool *p, struct adopt_miss *m, unsigned *kept)
{
    agx_os *os = g->dev.os;
    struct agx_gpu_rctx *rc = &p->rc[k];
    struct agx_ksm_uctx *u;
    struct agx_rnd *r;
    uint64_t last = 0;
    agx_status st;

    if (o->slot != k || o->ctx == 0 || o->ctx > AGX_GPU_UCTX_N) {
        *m = (struct adopt_miss){.what = "record (slot / context id out of range)"};
        return AGX_EINVAL;
    }
    {
        uint8_t *z = (uint8_t *)rc;

        for (size_t i = 0; i < sizeof *rc; i++)
            z[i] = 0;
    }
    u = &g->uctx[o->ctx - 1];
    *u = (struct agx_ksm_uctx){0};
    st = adopt_user_uat(&u->uat, g->dev.uat, os, o, m);
    if (st != AGX_OK)
        return st;
    u->out_pa = o->out_pa;
    u->out_va = o->out_pa != 0 ? get(os, o->out_pa, o->out_bytes) : NULL;
    if (o->out_pa != 0 && u->out_va == NULL && !o->no_out) {
        u->out_va = kept_get(os, &u->uat, g->ksm.b[AGX_KSM_B_OUT].gpu, o->out_pa, o->out_bytes, kva_get(o, AGX_DESC_RSLOT_RB));
        *kept += u->out_va != NULL;
    }
    if (o->out_pa != 0 && u->out_va == NULL) {
        *m = (struct adopt_miss){.what = "OUT buffer", .pa = o->out_pa, .bytes = o->out_bytes};
        return AGX_EUNRESOLVED;
    }
    u->mirror = o->mirror;
    u->no_out = o->no_out != 0;
    u->ready = 0;
    u->parked = 1;
    r = &rc->rnd;
    agx_rnd_cfg_reset(&r->cfg);
    for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
        const struct agx_desc_buf *s = &o->b[i];

        if (s->pa == 0)
            continue;
        r->b[i] = (struct agx_ksm_buf){.pa = s->pa, .fwva = s->fwva, .gpu = s->gpu, .bytes = s->bytes};
        r->b[i].va = get(os, s->pa, s->bytes);
        if (r->b[i].va == NULL) {
            r->b[i].va = kept_get(os, g->mm.uat, s->fwva, s->pa, s->bytes, kva_get(o, i)); /* the firmware-side map of every render buffer is context 0's */
            *kept += r->b[i].va != NULL;
        }
        if (r->b[i].va == NULL) {
            *m = (struct adopt_miss){.what = "render buffer", .pa = s->pa, .bytes = s->bytes};
            return AGX_EUNRESOLVED;
        }
        r->lay.gpu[i] = s->gpu;
        r->lay.fw[i] = s->fwva;
    }
    r->lay.stamp_fw = g->ksm.b[AGX_KSM_B_STAMP].fwva;
    r->lay.hwm_gpu = g->ksm.b[AGX_KSM_B_HWM].gpu;
    r->pmb_alias = o->alias[0];
    r->rtm_alias = o->alias[1];
    r->pml_alias = o->alias[2];
    r->opb_alias = o->alias[3];
    r->win6 = o->win6;
    r->c0_mask = o->c0_mask;
    r->c0_only = o->c0_only;
    r->guat = &u->uat;
    r->allocated = 1;
    r->queues = 1; /* the firmware still has the registration of this slot's queue pair */
    r->ts[0] = agx_attach_ts_scan(r->b[AGX_RB_KQ_TA].va, 256, AGX_KSM_ENTRY_BYTES, &last);
    r->last_ta_ts = last;
    r->ts[1] = agx_attach_ts_scan(r->b[AGX_RB_KQ_3D].va, 256, AGX_KSM_ENTRY_BYTES, &last);
    r->last_3d_ts = last;
    r->have_prev3d = last != 0;
    r->job_n = stamp_job_n(g, k);
    rc->slot = o->slot;
    rc->ctx = o->ctx;
    rc->hwbuf = o->hwbuf;
    rc->owners = o->owners;
    rc->ready = 0;
    rc->parked = 1;
    /* SECS0: the slot comes back with the masks its old image gave it (c0_mask / c0_only above): bring its user context in line with THIS image's policy (SECPLAN section 1, fact 1). A slot that cannot
     * be reconciled is dropped like any other adopt failure (the caller zeroes it and quarantines it). */
    if (agx_gpu_rctx_reconcile(g, rc, "adopt") < 0) {
        *m = (struct adopt_miss){.what = "user-context mapping policy (reconcile failed)"};
        return AGX_EUNRESOLVED;
    }
    p->state[k] = AGX_RSLOT_PARKED;
    return AGX_OK;
}

agx_status agx_attach_adopt_rctx(const struct agx_desc *d, struct agx_gpu *g, struct agx_gpu_rctx_pool *p, unsigned *dropped)
{
    agx_os *os = g->dev.os;
    const struct agx_desc_rslots *x;
    const uint64_t end = desc_pool_end(d);
    agx_status first = AGX_OK;
    unsigned nd = 0, na = 0, nk = 0;

    if (dropped != NULL)
        *dropped = 0;
    if (d->rslot_pa == 0 || d->rslot_n == 0)
        return AGX_OK;
    /* the whole block unusable: nothing adopted, every slot stays FREE (the firmware keeps the old registrations; a fresh create of the slot registers again, as every driver before run5 did) */
    if (d->rslot_bytes != sizeof *x) {
        agx_log(os, "agx: attach: the parked render slot block has %u bytes, this driver's is %u: %u parked slot(s) dropped, none adopted\n", (unsigned)d->rslot_bytes, (unsigned)sizeof *x, (unsigned)d->rslot_n);
        if (dropped != NULL)
            *dropped = d->rslot_n;
        return AGX_EINVAL;
    }
    x = get(os, d->rslot_pa, sizeof *x);
    if (x == NULL) {
        agx_log(os, "agx: attach: the parked render slot block at pa 0x%llx +0x%llx is outside the pool [0x%llx, 0x%llx): %u parked slot(s) dropped, none adopted\n", (unsigned long long)d->rslot_pa,
                (unsigned long long)sizeof *x, (unsigned long long)d->pool_pa, (unsigned long long)end, (unsigned)d->rslot_n);
        if (dropped != NULL)
            *dropped = d->rslot_n;
        return AGX_EUNRESOLVED;
    }
    if (x->magic != AGX_DESC_RSLOTS_MAGIC || blk_crc(x, sizeof *x) != d->rslot_crc) {
        agx_log(os, "agx: attach: the parked render slot block at pa 0x%llx is damaged (magic / checksum): %u parked slot(s) dropped, none adopted\n", (unsigned long long)d->rslot_pa, (unsigned)d->rslot_n);
        if (dropped != NULL)
            *dropped = d->rslot_n;
        return AGX_EINVAL;
    }
    for (unsigned k = 0; k < AGX_GPU_RCTX_SLOTS && k < AGX_DESC_MAX_RSLOT; k++) {
        const struct agx_desc_rslot *o = &x->s[k];
        struct adopt_miss m = {0};
        unsigned kept = 0;
        agx_status st;

        if (!o->used)
            continue;
        st = adopt_slot(o, k, g, p, &m, &kept);
        if (st == AGX_OK) {
            na++;
            nk += kept != 0;
            continue;
        }
        /* drop this slot, keep the others and the adapter: what adopt_slot wrote is zeroed (it allocated nothing), the slot is quarantined for this instance (BROKEN: its firmware
         * channels are still registered, so it is not handed out); the next stop does not carry it, and the instance after that makes it fresh */
        if (o->ctx != 0 && o->ctx <= AGX_GPU_UCTX_N)
            g->uctx[o->ctx - 1] = (struct agx_ksm_uctx){0};
        {
            uint8_t *z = (uint8_t *)&p->rc[k];

            for (size_t i = 0; i < sizeof p->rc[k]; i++)
                z[i] = 0;
        }
        p->state[k] = AGX_RSLOT_BROKEN;
        agx_log(os, "agx: attach: render slot %u (context %u) dropped, status %d: its %s at pa 0x%llx +0x%llx is not in the pool [0x%llx, 0x%llx); the slot is quarantined for this instance\n", k,
                (unsigned)o->ctx, (int)st, m.what != NULL ? m.what : "?", (unsigned long long)m.pa, (unsigned long long)m.bytes, (unsigned long long)d->pool_pa, (unsigned long long)end);
        if (first == AGX_OK)
            first = st;
        nd++;
    }
    if (dropped != NULL)
        *dropped = nd;
    agx_log(os, "agx: attach: render slots: %u adopted (%u of them through kept blocks outside the pool), %u dropped\n", na, nk, nd);
    return first;
}
