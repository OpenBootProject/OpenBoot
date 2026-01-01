/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Milestone M2, pure parts of the kernel side: see agx_m2.h. */
#include "agx_m2.h"

/* ---- 1. fixed VAs -------------------------------------------------------------------------------------------------------------------------------------------- */
unsigned agx_m2_reservations(struct agx_m2_resv out[AGX_M2_MAX_RESV])
{
    const uint64_t r6 = 0x7200000000ull /* AGX_KSM_GPU_R6_BASE (agx_chan.h; the host test pins the equality) */, shift = 0x1000000000ull;
    const struct agx_m2_resv t[AGX_M2_MAX_RESV] = {
        {AGX_M2_LOW_ALIAS_BASE, AGX_M2_LEAF_COVER, 1, "low alias window (UMD maps the layout's first 32 MiB here)"},
        {AGX_M2_USC_BASE, AGX_M2_USC_WINDOW, 1, "shader heap + render target window (2^40; the layout's pools follow the render target: 256 MiB hold an 8192 x 4096 RGBA8 target)"},
        {r6 - shift, 0x80000000ull, 0, "range 6 - 2^36 alias (driver)"},
        {r6, 0x80000000ull, 0, "range 6 kernel windows (driver)"},
        {r6 + shift, 0x80000000ull, 0, "range 6 + 2^36 alias (driver)"},
        /* SECFIX1 F7: the KSM user window (AGX_KSM_VAWIN_BASE / _BYTES, agx_chan.h; the host test pins the equality): the driver's own leaves in every user context. Without it VidMm could map a
         * process allocation over them and "VidMm reused a VA" would replace the driver's leaf */
        {0x10040000000ull, 0x2000000ull, 0, "KSM user window (driver)"},
    };

    for (unsigned i = 0; i < AGX_M2_MAX_RESV; i++)
        out[i] = t[i];
    return AGX_M2_MAX_RESV;
}

/* [va, va + bytes) is inside bank 0 (below 2^42) and clear of the driver-only reservations (the range-6 windows: the same list agx_gpuva_range_ok guards, repeated here so that the UMD harness can link this file alone) */
_Bool agx_m2_va_ok(uint64_t va, uint64_t bytes)
{
    struct agx_m2_resv rv[AGX_M2_MAX_RESV];
    const unsigned n = agx_m2_reservations(rv);

    if (bytes == 0 || bytes > (1ull << 42) || va > (1ull << 42) - bytes)
        return 0;
    for (unsigned i = 0; i < n; i++)
        if (!rv[i].user_map && va < rv[i].base + rv[i].size && va + bytes > rv[i].base)
            return 0;
    return 1;
}

/* ---- 2. private data ----------------------------------------------------------------------------------------------------------------------------------------- */
const char *agx_m2_priv_why_str(enum agx_m2_priv_why why)
{
    switch (why) {
    case AGX_M2P_OK: return "ok";
    case AGX_M2P_NULL: return "no private data";
    case AGX_M2P_SIZE: return "wrong private data size";
    case AGX_M2P_MAGIC: return "bad magic";
    case AGX_M2P_VERSION: return "unknown version";
    case AGX_M2P_KIND: return "bad kind / node";
    case AGX_M2P_FLAGS: return "bad flags";
    case AGX_M2P_LAYOUT: return "bad layout";
    case AGX_M2P_EXTENT: return "bad size";
    case AGX_M2P_TEXTURE: return "bad texture description";
    case AGX_M2P_FIXED_VA: return "bad fixed VA";
    case AGX_M2P_MBZ: return "must-be-zero field set";
    case AGX_M2P_USC: return "shader window base is not the proven layout's";
    case AGX_M2P_PREFILL: return "bad GPU-only / pre-fill description";
    case AGX_M2P_COMPL: return "bad completion word buffer VA (not 4 KB aligned, in the low window, or past the 42-bit space)";
    }
    return "?";
}

static agx_status bad(enum agx_m2_priv_why *why, enum agx_m2_priv_why w)
{
    if (why != NULL)
        *why = w;
    return AGX_EINVAL;
}

agx_status agx_m2_alloc_priv_check(const void *priv, size_t len, struct agx_m2_alloc *out, enum agx_m2_priv_why *why)
{
    agx_alloc_priv p;
    const uint32_t known = AGX_ALLOC_FLAG_CPU_VISIBLE | AGX_ALLOC_FLAG_READBACK | AGX_ALLOC_FLAG_UPLOAD | AGX_ALLOC_FLAG_FIXED_VA | AGX_ALLOC_FLAG_GPU_ONLY | AGX_ALLOC_FLAG_PREFILL |
                         AGX_ALLOC_FLAG_PRIMARY;

    if (why != NULL)
        *why = AGX_M2P_OK;
    if (priv == NULL)
        return bad(why, AGX_M2P_NULL);
    if (len != sizeof p)
        return bad(why, AGX_M2P_SIZE);
    agx_abi_copy(&p, priv, sizeof p);
    if (p.magic != AGX_ALLOC_MAGIC)
        return bad(why, AGX_M2P_MAGIC);
    if (p.version != AGX_PRIV_VERSION)
        return bad(why, AGX_M2P_VERSION);
    if (p.kind != AGX_ALLOC_KIND_BUFFER && p.kind != AGX_ALLOC_KIND_TARGET)
        return bad(why, AGX_M2P_KIND);
    if ((p.flags & ~known) != 0 || (p.fixed_va != 0 && (p.flags & AGX_ALLOC_FLAG_FIXED_VA) == 0)) /* FIXED_VA with fixed_va 0 is legal: the window at VA 0 */
        return bad(why, AGX_M2P_FLAGS);
    if (p.prefill != 0 && (p.flags & AGX_ALLOC_FLAG_PREFILL) == 0)
        return bad(why, AGX_M2P_MBZ);
    if (p.layout != AGX_LAYOUT_LINEAR && p.layout != AGX_LAYOUT_COMPRESSED)
        return bad(why, AGX_M2P_LAYOUT);
    if (p.layout == AGX_LAYOUT_COMPRESSED && p.kind != AGX_ALLOC_KIND_TARGET)
        return bad(why, AGX_M2P_LAYOUT);
    if (p.size_bytes == 0 || p.size_bytes > (1ull << 36))
        return bad(why, AGX_M2P_EXTENT);
    if (p.kind == AGX_ALLOC_KIND_TARGET) {
        const int depth = p.format == AGX_FMT_D32_FLOAT;      /* the depth plane of a pass (agx-depth): compressed only, 4 bytes per pixel */

        if (p.width == 0 || p.height == 0 || p.width > AGX_SUBMIT_MAX_DIM || p.height > AGX_SUBMIT_MAX_DIM || (agx_fmt_bpp(p.format) == 0 && !depth))
            return bad(why, AGX_M2P_TEXTURE);
        if (depth && p.layout != AGX_LAYOUT_COMPRESSED)
            return bad(why, AGX_M2P_LAYOUT);
        if (p.layout == AGX_LAYOUT_LINEAR && p.pitch_bytes < p.width * agx_fmt_bpp(p.format))
            return bad(why, AGX_M2P_TEXTURE);
        if (p.layout == AGX_LAYOUT_COMPRESSED && p.pitch_bytes != 0)
            return bad(why, AGX_M2P_TEXTURE);
    } else if (p.width != 0 || p.height != 0 || p.pitch_bytes != 0 || p.format != 0) {
        return bad(why, AGX_M2P_TEXTURE);
    }
    if ((p.flags & AGX_ALLOC_FLAG_PRIMARY) && p.kind != AGX_ALLOC_KIND_TARGET) /* DISPLAY.md 2A: only a 2-D target is a scan-out surface */
        return bad(why, AGX_M2P_FLAGS);
    if ((p.flags & AGX_ALLOC_FLAG_GPU_ONLY) && (p.flags & AGX_ALLOC_FLAG_CPU_VISIBLE))
        return bad(why, AGX_M2P_PREFILL);
    if (p.flags & AGX_ALLOC_FLAG_PREFILL) {
        const uint64_t db = AGX_PREFILL_DATA_BYTES(p.prefill), tb = AGX_PREFILL_TAG_BYTES(p.prefill);

        if (!(p.flags & AGX_ALLOC_FLAG_GPU_ONLY) || p.kind != AGX_ALLOC_KIND_TARGET || p.layout != AGX_LAYOUT_COMPRESSED || (p.prefill >> 56) != 0 || db == 0 || tb == 0 || db + tb > p.size_bytes)
            return bad(why, AGX_M2P_PREFILL);
    }
    if (p.flags & AGX_ALLOC_FLAG_FIXED_VA) {
        const uint64_t va = p.fixed_va;
        /* a fixed VA below 32 MiB is the UMD's layout address (mapped through the alias window by the UMD: the KMD never sees it in the private data as an address VidMm maps); it must be 64 KB aligned like every VidMm mapping */
        if ((va & 0xFFFFull) != 0 || (p.size_bytes & 0xFFFFull) != 0)
            return bad(why, p.size_bytes & 0xFFFFull ? AGX_M2P_EXTENT : AGX_M2P_FIXED_VA);
        if (!agx_m2_va_ok(va, p.size_bytes))
            return bad(why, AGX_M2P_FIXED_VA);
    }
    if (out != NULL) {
        out->size_bytes = p.size_bytes;
        out->kind = p.kind;
        out->flags = p.flags;
        out->layout = p.layout;
        out->width = p.width;
        out->height = p.height;
        out->pitch_bytes = p.pitch_bytes;
        out->format = p.format;
        out->fixed_va = p.fixed_va;
        out->prefill = p.prefill;
    }
    return AGX_OK;
}

void agx_m2_prefill_apply(uint64_t prefill, uint64_t off, uint8_t *dst, uint64_t n)
{
    const uint64_t t0 = AGX_PREFILL_DATA_BYTES(prefill), t1 = t0 + AGX_PREFILL_TAG_BYTES(prefill), end = off + n;
    const uint8_t tag = AGX_PREFILL_TAG(prefill);
    uint64_t i;

    if (dst == NULL)
        return;
    for (i = 0; i < n; i++)
        dst[i] = 0;
    if (end <= t0 || off >= t1)
        return;
    for (i = (off > t0 ? off : t0); i < (end < t1 ? end : t1); i++)
        dst[i - off] = tag;
}

void agx_m2_alloc_answer(const struct agx_m2_alloc *d, struct agx_m2_alloc_ans *ans)
{
    const _Bool gpu_only = d != NULL && (d->flags & AGX_ALLOC_FLAG_GPU_ONLY) != 0;

    ans->gpu_only = gpu_only;
    ans->cpu_visible = !gpu_only;
    ans->explicit_residency = gpu_only && (d->flags & AGX_ALLOC_FLAG_PREFILL) != 0;
    ans->prefill_pending = ans->explicit_residency;
}

agx_status agx_m2_ctx_priv_check(const void *priv, size_t len, struct agx_m2_ctx *out, enum agx_m2_priv_why *why)
{
    agx_ctx_priv p;

    if (why != NULL)
        *why = AGX_M2P_OK;
    if (priv == NULL)
        return bad(why, AGX_M2P_NULL);
    if (len != sizeof p)
        return bad(why, AGX_M2P_SIZE);
    agx_abi_copy(&p, priv, sizeof p);
    if (p.magic != AGX_CTX_MAGIC)
        return bad(why, AGX_M2P_MAGIC);
    if (p.version != AGX_SUBMIT_VERSION)
        return bad(why, AGX_M2P_VERSION);
    if (p.node != 0)
        return bad(why, AGX_M2P_KIND);
    if (p.compl_va != 0 && ((p.compl_va & 0xFFFull) != 0 || p.compl_va < AGX_LOW_VA_LIMIT || p.compl_va > (1ull << 42) - AGX_COMPL_BYTES))
        return bad(why, AGX_M2P_COMPL);
    if (p.usc_exec_base != AGX_UMD_USC_EXEC_BASE)
        return bad(why, AGX_M2P_USC);
    if (out != NULL) {
        out->usc_exec_base = p.usc_exec_base;
        out->compl_va = p.compl_va;
    }
    return AGX_OK;
}

/* ---- 3. what a process has mapped ----------------------------------------------------------------------------------------------------------------------------- */
void agx_vmap_init(struct agx_vmap *m)
{
    m->e = m->inl;
    m->cap = AGX_VMAP_MAX;
    m->n = 0;
    m->n_overflow = 0;
    m->al = NULL;
}

void agx_vmap_init_grow(struct agx_vmap *m, const struct agx_vmap_alloc *al)
{
    agx_vmap_init(m);
    m->al = al;
}

void agx_vmap_fini(struct agx_vmap *m)
{
    if (m->e != m->inl && m->al != NULL)
        m->al->free(m->al->ctx, m->e, (size_t)m->cap * sizeof m->e[0]);
    m->e = m->inl;
    m->cap = AGX_VMAP_MAX;
    m->n = 0;
}

/* room for `need` entries: doubles the heap array (copying the live ones) when there is an allocator and the limit allows */
static agx_status vm_room(struct agx_vmap *m, unsigned need)
{
    unsigned cap = m->cap;
    struct agx_vmap_ext *ne;

    if (need <= m->cap)
        return AGX_OK;
    if (m->al == NULL || need > AGX_VMAP_LIMIT)
        return AGX_ENOMEM;
    while (cap < need)
        cap *= 2;
    if (cap > AGX_VMAP_LIMIT)
        cap = AGX_VMAP_LIMIT;
    ne = m->al->alloc(m->al->ctx, (size_t)cap * sizeof ne[0]);
    if (ne == NULL)
        return AGX_ENOMEM;
    for (unsigned i = 0; i < m->n; i++)
        ne[i] = m->e[i];
    if (m->e != m->inl)
        m->al->free(m->al->ctx, m->e, (size_t)m->cap * sizeof m->e[0]);
    m->e = ne;
    m->cap = cap;
    return AGX_OK;
}

agx_status agx_vmap_copy(struct agx_vmap *dst, const struct agx_vmap *src)
{
    dst->n = 0;
    if (vm_room(dst, src->n) != AGX_OK)
        return AGX_ENOMEM;
    for (unsigned i = 0; i < src->n; i++)
        dst->e[i] = src->e[i];
    dst->n = src->n;
    dst->n_overflow = src->n_overflow;
    return AGX_OK;
}

static void vm_erase(struct agx_vmap *m, unsigned i)
{
    for (; i + 1 < m->n; i++)
        m->e[i] = m->e[i + 1];
    m->n--;
}

agx_status agx_vmap_add(struct agx_vmap *m, uint64_t va, uint64_t pa, uint64_t bytes)
{
    return agx_vmap_add_f(m, va, pa, bytes, 0);
}

agx_status agx_vmap_add_f(struct agx_vmap *m, uint64_t va, uint64_t pa, uint64_t bytes, uint32_t nocpu)
{
    unsigned i;

    nocpu = nocpu ? 1u : 0u;

    if (m == NULL || bytes == 0 || ((va | pa | bytes) & 0xFFFull) != 0 || va + bytes < va || pa + bytes < pa)
        return AGX_EINVAL;
    for (i = 0; i < m->n && m->e[i].va < va; i++)
        ;
    if ((i > 0 && m->e[i - 1].va + m->e[i - 1].bytes > va) || (i < m->n && va + bytes > m->e[i].va))
        return AGX_EINVAL; /* overlaps a recorded extent */
    if (i > 0 && m->e[i - 1].va + m->e[i - 1].bytes == va && m->e[i - 1].pa + m->e[i - 1].bytes == pa && m->e[i - 1].nocpu == nocpu) {
        m->e[i - 1].bytes += bytes;
        if (i < m->n && m->e[i - 1].va + m->e[i - 1].bytes == m->e[i].va && m->e[i - 1].pa + m->e[i - 1].bytes == m->e[i].pa && m->e[i - 1].nocpu == m->e[i].nocpu) {
            m->e[i - 1].bytes += m->e[i].bytes;
            vm_erase(m, i);
        }
        return AGX_OK;
    }
    if (i < m->n && va + bytes == m->e[i].va && pa + bytes == m->e[i].pa && m->e[i].nocpu == nocpu) {
        m->e[i].va = va;
        m->e[i].pa = pa;
        m->e[i].bytes += bytes;
        return AGX_OK;
    }
    if (vm_room(m, m->n + 1) != AGX_OK) {
        m->n_overflow++;
        return AGX_ENOMEM;
    }
    for (unsigned j = m->n; j > i; j--)
        m->e[j] = m->e[j - 1];
    m->e[i].va = va;
    m->e[i].pa = pa;
    m->e[i].bytes = bytes;
    m->e[i].nocpu = nocpu;
    m->e[i].pad = 0;
    m->n++;
    return AGX_OK;
}

agx_status agx_vmap_remove(struct agx_vmap *m, uint64_t va, uint64_t bytes)
{
    const uint64_t end = va + bytes;
    unsigned i;

    if (m == NULL || bytes == 0 || end < va)
        return AGX_EINVAL;
    /* a split of one extent needs a free slot: check before changing anything */
    for (i = 0; i < m->n; i++)
        if (m->e[i].va < va && m->e[i].va + m->e[i].bytes > end && vm_room(m, m->n + 1) != AGX_OK) {
            m->n_overflow++;
            return AGX_ENOMEM;
        }
    for (i = 0; i < m->n;) {
        struct agx_vmap_ext *x = &m->e[i];
        const uint64_t xe = x->va + x->bytes;

        if (xe <= va || x->va >= end) {
            i++;
        } else if (x->va >= va && xe <= end) {
            vm_erase(m, i);
        } else if (x->va < va && xe > end) { /* split */
            struct agx_vmap_ext tail = {end, x->pa + (end - x->va), xe - end, x->nocpu, 0};

            x->bytes = va - x->va;
            for (unsigned j = m->n; j > i + 1; j--)
                m->e[j] = m->e[j - 1];
            m->e[i + 1] = tail;
            m->n++;
            i += 2;
        } else if (x->va < va) { /* cut the end */
            x->bytes = va - x->va;
            i++;
        } else { /* cut the start */
            x->pa += end - x->va;
            x->bytes = xe - end;
            x->va = end;
            i++;
        }
    }
    return AGX_OK;
}

_Bool agx_vmap_covers(const struct agx_vmap *m, uint64_t va, uint64_t bytes)
{
    uint64_t cur = va, end = va + bytes;

    if (bytes == 0)
        return 1;
    if (end < va)
        return 0;
    for (unsigned i = 0; i < m->n && cur < end; i++)
        if (m->e[i].va <= cur && cur < m->e[i].va + m->e[i].bytes)
            cur = m->e[i].va + m->e[i].bytes;
    return cur >= end;
}

/* ---- 4. the submission queue ------------------------------------------------------------------------------------------------------------------------------------- */
void agx_subq_init(struct agx_subq *q)
{
    q->n = 0;
    q->n_queued = q->n_ok = q->n_failed = q->n_watchdog = q->n_late = q->n_hung = q->n_reset = 0;
    q->last_aborted_fence = 0;
    q->last_reported_fence = 0;
    q->n_render_in = q->n_render_out = 0;
    for (unsigned i = 0; i < AGX_SUBQ_MAX; i++)
        q->r[i] = (struct agx_subq_req){0};
}

int agx_subq_push(struct agx_subq *q, uint32_t fence, uint32_t node, uint32_t engine, void *ctx, void *blob, size_t len)
{
    for (unsigned i = 0; i < AGX_SUBQ_MAX; i++) {
        if (q->r[i].state != AGX_SQ_FREE)
            continue;
        q->r[i] = (struct agx_subq_req){AGX_SQ_QUEUED, fence, node, engine, ctx, blob, len, 0, AGX_OK, AGX_SQR_NONE, 0, 0};
        q->order[q->n++] = i;
        q->n_queued++;
        if (blob != NULL)
            q->n_render_in++;
        return (int)i;
    }
    return -1;
}

int agx_subq_take(struct agx_subq *q, uint64_t now_ms)
{
    for (unsigned i = 0; i < q->n; i++)
        if (q->r[q->order[i]].state == AGX_SQ_RUNNING)
            return -1;
    for (unsigned i = 0; i < q->n; i++) {
        struct agx_subq_req *r = &q->r[q->order[i]];

        if (r->state == AGX_SQ_QUEUED) {
            r->state = AGX_SQ_RUNNING;
            r->started_ms = now_ms;
            return (int)q->order[i];
        }
    }
    return -1;
}

enum agx_subq_report agx_subq_finish(struct agx_subq *q, int idx, agx_status result)
{
    struct agx_subq_req *r;
    enum agx_subq_report rep;

    if (idx < 0 || (unsigned)idx >= AGX_SUBQ_MAX || q->r[idx].state != AGX_SQ_RUNNING)
        return AGX_SQR_NONE;
    r = &q->r[idx];
    r->result = result;
    r->state = AGX_SQ_DONE;
    if (r->reported != AGX_SQR_NONE) { /* the watchdog got there first: nothing is reported twice */
        q->n_late++;
        return AGX_SQR_NONE;
    }
    rep = result == AGX_OK ? AGX_SQR_COMPLETED : AGX_SQR_FAULTED;
    r->reported = rep;
    q->last_reported_fence = r->fence;
    if (rep == AGX_SQR_COMPLETED)
        q->n_ok++;
    else
        q->n_failed++;
    return rep;
}

int agx_subq_watchdog(struct agx_subq *q, uint64_t now_ms, uint64_t timeout_ms)
{
    for (unsigned i = 0; i < q->n; i++) {
        struct agx_subq_req *r = &q->r[q->order[i]];

        if (r->state == AGX_SQ_RUNNING && r->reported == AGX_SQR_NONE && now_ms - r->started_ms >= timeout_ms) {
            r->reported = AGX_SQR_FAULTED;
            if (r->hung) /* no core call is running for it any more: the backstop ends it here (the glue frees the blob and releases the slot) */
                r->state = AGX_SQ_DONE;
            q->last_reported_fence = r->fence;
            q->n_watchdog++;
            return (int)q->order[i];
        }
    }
    return -1;
}

void agx_subq_release(struct agx_subq *q, int idx)
{
    if (idx < 0 || (unsigned)idx >= AGX_SUBQ_MAX || q->r[idx].state != AGX_SQ_DONE)
        return;
    if (q->r[idx].blob != NULL)
        q->n_render_out++;
    q->r[idx] = (struct agx_subq_req){0};
    for (unsigned i = 0; i < q->n; i++)
        if (q->order[i] == (unsigned)idx) {
            for (unsigned j = i; j + 1 < q->n; j++)
                q->order[j] = q->order[j + 1];
            q->n--;
            break;
        }
}

unsigned agx_subq_flush(struct agx_subq *q, int out[AGX_SUBQ_MAX])
{
    unsigned n = 0;

    for (unsigned i = 0; i < q->n; i++) {
        struct agx_subq_req *r = &q->r[q->order[i]];

        if (r->state == AGX_SQ_QUEUED) {
            r->state = AGX_SQ_DONE;
            r->result = AGX_EIO;
            r->reported = AGX_SQR_FAULTED;
            q->n_failed++;
            out[n++] = (int)q->order[i];
        }
    }
    return n;
}

int agx_subq_mark_hung(struct agx_subq *q, int idx)
{
    if (idx < 0 || (unsigned)idx >= AGX_SUBQ_MAX || q->r[idx].state != AGX_SQ_RUNNING || q->r[idx].reported != AGX_SQR_NONE)
        return 0;
    q->r[idx].hung = 1;
    q->r[idx].result = AGX_ETIMEDOUT;
    q->n_hung++;
    return 1;
}

int agx_subq_hung_fence(const struct agx_subq *q, uint32_t *fence)
{
    for (unsigned i = 0; i < q->n; i++) {
        const struct agx_subq_req *r = &q->r[q->order[i]];

        if (r->state == AGX_SQ_RUNNING && r->hung && r->reported == AGX_SQR_NONE) {
            if (fence != NULL)
                *fence = r->fence;
            return 1;
        }
    }
    return 0;
}

unsigned agx_subq_reset(struct agx_subq *q, int out[AGX_SUBQ_MAX], uint32_t *last_aborted)
{
    unsigned n = 0;

    *last_aborted = 0;
    for (unsigned i = 0; i < q->n; i++) {
        struct agx_subq_req *r = &q->r[q->order[i]];

        if (r->state == AGX_SQ_RUNNING && r->hung && r->reported == AGX_SQR_NONE)
            *last_aborted = r->fence; /* the packet aborted in the middle of its execution */
        else if (r->state != AGX_SQ_QUEUED)
            continue; /* a running request that is not hung, or a finished one: the glue never calls this while a core call is in flight */
        r->state = AGX_SQ_DONE;
        r->result = AGX_EIO;
        r->reported = AGX_SQR_ABORTED;
        out[n++] = (int)q->order[i];
    }
    q->n_reset++;
    q->last_aborted_fence = *last_aborted;
    return n;
}

int agx_subq_running(const struct agx_subq *q)
{
    for (unsigned i = 0; i < q->n; i++)
        if (q->r[q->order[i]].state == AGX_SQ_RUNNING)
            return 1;
    return 0;
}

int agx_subq_preempt_blocked(const struct agx_subq *q)
{
    for (unsigned i = 0; i < q->n; i++) {
        enum agx_subq_state st = q->r[q->order[i]].state;

        if (st == AGX_SQ_RUNNING || st == AGX_SQ_DONE)
            return 1;
    }
    return 0;
}

/* ---- D3D11-PATH D.30: the queue state per context and the stuck-entry watchdog ---- */
void agx_subq_stamp(struct agx_subq *q, int idx, uint64_t now_ms)
{
    if (idx >= 0 && (unsigned)idx < AGX_SUBQ_MAX && q->r[idx].state != AGX_SQ_FREE)
        q->r[idx].queued_ms = now_ms;
}

const char *agx_subq_wait_str(enum agx_subq_wait w)
{
    switch (w) {
    case AGX_SQW_NONE: return "none";
    case AGX_SQW_CORE: return "core";         /* it runs; the core's own wait bounds it */
    case AGX_SQW_RUNNING: return "running";   /* behind the request that runs */
    case AGX_SQW_HUNG: return "hung-tdr";     /* behind a hung request: dxgkrnl's TDR */
    case AGX_SQW_TDR_HOLD: return "tdr-hold"; /* an engine reset runs */
    case AGX_SQW_THREAD: return "thread";     /* nothing runs: the submission thread has not taken it */
    }
    return "?";
}

enum agx_subq_wait agx_subq_wait_of(const struct agx_subq *q, int idx, int tdr_hold, uint32_t *on_fence)
{
    const struct agx_subq_req *r;

    *on_fence = 0;
    if (idx < 0 || (unsigned)idx >= AGX_SUBQ_MAX)
        return AGX_SQW_NONE;
    r = &q->r[idx];
    if (r->state == AGX_SQ_RUNNING)
        return r->hung ? AGX_SQW_HUNG : AGX_SQW_CORE;
    if (r->state != AGX_SQ_QUEUED)
        return AGX_SQW_NONE;
    for (unsigned i = 0; i < q->n; i++) { /* the core serialises: at most one RUNNING slot */
        const struct agx_subq_req *o = &q->r[q->order[i]];

        if (o->state == AGX_SQ_RUNNING) {
            *on_fence = o->fence;
            return o->hung ? AGX_SQW_HUNG : AGX_SQW_RUNNING;
        }
    }
    return tdr_hold ? AGX_SQW_TDR_HOLD : AGX_SQW_THREAD;
}

unsigned agx_subq_ctx_states(const struct agx_subq *q, uint64_t now_ms, int tdr_hold, struct agx_subq_ctxstate out[AGX_SUBQ_MAX])
{
    unsigned n = 0;

    for (unsigned i = 0; i < q->n; i++) {
        const int idx = (int)q->order[i];
        const struct agx_subq_req *r = &q->r[idx];
        struct agx_subq_ctxstate *c = NULL;

        if (r->state != AGX_SQ_QUEUED && r->state != AGX_SQ_RUNNING)
            continue;
        for (unsigned k = 0; k < n; k++)
            if (out[k].ctx == r->ctx)
                c = &out[k];
        if (c == NULL) { /* the first (oldest, FIFO order) entry of this context */
            c = &out[n++];
            *c = (struct agx_subq_ctxstate){0};
            c->ctx = r->ctx;
            c->oldest_fence = r->fence;
            c->oldest_age_ms = (r->queued_ms != 0 && now_ms > r->queued_ms) ? now_ms - r->queued_ms : 0;
            c->wait = agx_subq_wait_of(q, idx, tdr_hold, &c->wait_fence);
        }
        if (r->state == AGX_SQ_RUNNING)
            c->running++;
        else
            c->queued++;
        if (r->blob == NULL)
            c->empty++;
    }
    return n;
}

int agx_subq_stuck(const struct agx_subq *q, uint64_t now_ms, uint64_t limit_ms, int tdr_hold, enum agx_subq_wait *why, uint32_t *on_fence, uint64_t *age_ms)
{
    for (unsigned i = 0; i < q->n; i++) {
        const int idx = (int)q->order[i];
        const struct agx_subq_req *r = &q->r[idx];
        uint64_t since;

        if (r->state == AGX_SQ_QUEUED)
            since = r->queued_ms;
        else if (r->state == AGX_SQ_RUNNING && !r->hung && r->reported == AGX_SQR_NONE)
            since = r->started_ms;
        else if (r->state == AGX_SQ_RUNNING && r->hung)
            continue; /* the hung one itself is dxgkrnl's (TDR) and the backstop's; the entries behind it are named HUNG */
        else
            continue;
        if (since == 0 || now_ms < since || now_ms - since < limit_ms)
            continue;
        *why = agx_subq_wait_of(q, idx, tdr_hold, on_fence);
        *age_ms = now_ms - since;
        return idx;
    }
    return -1;
}

enum agx_subq_unblock agx_subq_unblock_action(enum agx_subq_wait why)
{
    return why == AGX_SQW_THREAD ? AGX_SQU_KICK : AGX_SQU_LOG;
}

/* ---- D3D11-PATH D.13 ---- */
enum agx_scv_why agx_scv_check(int has_ctx, int has_priv, uint32_t umd_size, uint32_t priv_size, uint32_t max)
{
    if (!has_ctx)
        return AGX_SCV_NO_CONTEXT;
    if (!has_priv)
        return AGX_SCV_NO_PRIV;
    if (umd_size == 0)
        return AGX_SCV_UMD_EMPTY;
    if (umd_size > priv_size)
        return AGX_SCV_UMD_OVER_PRIV;
    if (umd_size > max)
        return AGX_SCV_UMD_OVER_MAX;
    return AGX_SCV_OK;
}

_Bool agx_scv_present_no_work(int present, int flip, uint32_t umd_size)
{
    return (present || flip) && umd_size == 0;
}

const char *agx_scv_why_str(enum agx_scv_why why)
{
    switch (why) {
    case AGX_SCV_OK: return "ok";
    case AGX_SCV_NO_CONTEXT: return "no context";
    case AGX_SCV_NO_PRIV: return "no private data pointer";
    case AGX_SCV_UMD_EMPTY: return "the UMD private data is empty";
    case AGX_SCV_UMD_OVER_PRIV: return "the UMD private data is larger than DmaBufferPrivateDataSize";
    case AGX_SCV_UMD_OVER_MAX: return "the UMD private data is larger than AGX_SUBMIT_PRIV_MAX";
    }
    return "?";
}

int agx_compl_locate(const struct agx_vmap *vm, uint64_t va, uint64_t *pa)
{
    for (unsigned i = 0; i < vm->n; i++) {
        const struct agx_vmap_ext *e = &vm->e[i];

        if (va >= e->va && va - e->va < e->bytes && e->bytes - (va - e->va) >= 8) {
            *pa = e->pa + (va - e->va);
            return 1;
        }
    }
    return 0;
}

uint64_t agx_compl_next(uint64_t ctx_va, uint64_t *ctx_n, uint64_t *proc_n, uint64_t *va)
{
    if (ctx_va != 0) {
        *va = ctx_va;
        return ++*ctx_n;
    }
    *va = AGX_COMPL_VA;
    return ++*proc_n;
}

int agx_compl_cookie_ok(uint64_t ctx_va, uint64_t cookie_read)
{
    return ctx_va == 0 || cookie_read == AGX_COMPL_COOKIE(ctx_va);
}

void agx_evring_put(struct agx_evring *r, uint32_t seq, const struct agx_evrec *e)
{
    struct agx_evrec *d = &r->r[seq % AGX_EVRING_N];

    d->seq = 0; /* a reader skips a record while it is rewritten */
    d->ms = e->ms;
    d->ctx = e->ctx;
    d->va = e->va;
    d->pa = e->pa;
    d->val = e->val;
    d->kind = e->kind;
    d->fence = e->fence;
    d->aux = e->aux;
    d->seq = seq;
}

const struct agx_evrec *agx_evring_newest(const struct agx_evring *r, uint32_t last_seq, unsigned k)
{
    const struct agx_evrec *e;

    if (k >= AGX_EVRING_N || k >= last_seq)
        return NULL;
    e = &r->r[(last_seq - k) % AGX_EVRING_N];
    return e->seq == last_seq - k ? e : NULL;
}

const char *agx_ev_kind_str(uint32_t kind)
{
    switch (kind) {
    case AGX_EV_SCV: return "scv";
    case AGX_EV_SCV_EMPTY: return "scv-empty";
    case AGX_EV_SCV_FAIL: return "scv-FAIL";
    case AGX_EV_COMPL: return "compl";
    case AGX_EV_COMPL_MISS: return "compl-MISS";
    case AGX_EV_COMPL_COOKIE: return "compl-COOKIE";
    case AGX_EV_COMPL_REFUSED: return "compl-refused";
    case AGX_EV_CTX: return "ctx";
    case AGX_EV_FENCE: return "fence";
    case AGX_EV_STUCK: return "queue-STUCK";
    }
    return "?";
}

/* ---- TDR-0x116.md: the adapter-reset budget ---- */
void agx_tdrb_init(struct agx_tdrb *b, uint32_t limit_count, uint32_t limit_time_s)
{
    *b = (struct agx_tdrb){0};
    if (limit_count == 0)
        limit_count = 5;
    if (limit_count > AGX_TDRB_MAX - 1)
        limit_count = AGX_TDRB_MAX - 1;
    if (limit_time_s == 0)
        limit_time_s = 60;
    if (limit_time_s > 3600)
        limit_time_s = 3600;
    b->limit_count = limit_count;
    b->window_ms = (uint64_t)limit_time_s * 1000u + AGX_TDRB_MARGIN_MS;
}

static void agx_tdrb_expire(struct agx_tdrb *b, uint64_t now_ms)
{
    while (b->n != 0 && now_ms - b->t_ms[b->head] >= b->window_ms) {
        b->head = (b->head + 1) % AGX_TDRB_MAX;
        b->n--;
    }
}

void agx_tdrb_note(struct agx_tdrb *b, uint64_t now_ms)
{
    agx_tdrb_expire(b, now_ms);
    if (b->n == AGX_TDRB_MAX) { /* more than the ring holds inside one window: the oldest goes (the hold is already on far earlier) */
        b->head = (b->head + 1) % AGX_TDRB_MAX;
        b->n--;
    }
    b->t_ms[(b->head + b->n) % AGX_TDRB_MAX] = now_ms;
    b->n++;
    b->n_resets++;
}

unsigned agx_tdrb_recent(const struct agx_tdrb *b, uint64_t now_ms)
{
    unsigned k = 0;

    for (unsigned i = 0; i < b->n; i++)
        if (now_ms - b->t_ms[(b->head + i) % AGX_TDRB_MAX] < b->window_ms)
            k++;
    return k;
}

unsigned agx_tdrb_allowed(const struct agx_tdrb *b)
{
    return b->limit_count > 1 ? b->limit_count - 1 : 1;
}

uint64_t agx_tdrb_hold_ms(const struct agx_tdrb *b, uint64_t now_ms)
{
    const unsigned allowed = agx_tdrb_allowed(b);
    unsigned skip = 0, i, recent;

    for (i = 0; i < b->n && now_ms - b->t_ms[(b->head + i) % AGX_TDRB_MAX] >= b->window_ms; i++)
        skip++; /* expired, not yet dropped (a const reader) */
    recent = b->n - skip;
    if (recent < allowed)
        return 0;
    /* the (recent - allowed + 1)-th oldest live reset must leave the window */
    return b->t_ms[(b->head + skip + (recent - allowed)) % AGX_TDRB_MAX] + b->window_ms - now_ms;
}
