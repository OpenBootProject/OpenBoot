// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 (AVD-WDDM.md B1 part 2): the dart-avd0 mirror tree and the H.264 node-1 job, see agx_avd_mirror.h. Pure logic. */
#include "agx_avd_mirror.h"
#include "core/avd_core.h"
#include "core/avd_dart.h"

#define PGM (AGX_AVD_MT_PG - 1ull)
#define PTE_VALID 1ull

static uint32_t ld16(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
static uint32_t ld32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t ld64(const uint8_t *p) { return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32); }
static void st32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void mzero(void *d, size_t n) { volatile uint8_t *p = d; while (n--) *p++ = 0; }
static void mcopy(void *d, const void *s, size_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

static int in_kernel(uint64_t va) { return va >= AGX_AVD_KVA_BASE && va - AGX_AVD_KVA_BASE < AGX_AVD_KVA_SIZE; }
static uint64_t pte_pa(uint64_t e) { return ((e & 0x3ffffffc00ull) >> 10) << 14; }

/* ---- tree ---- */

int agx_avd_mt_init(struct agx_avd_mtree *t, const struct agx_avd_mops *ops)
{
    mzero(t, sizeof(*t));
    t->ops = ops;
    t->root.va = ops->tbl_alloc(ops->ctx, &t->root.pa);
    if (!t->root.va)
        return -1;
    if ((t->root.pa & PGM) || t->root.pa >= AGX_AVD_MT_VA_LIMIT) {
        ops->tbl_free(ops->ctx, t->root.va, t->root.pa);
        t->root.va = 0;
        return -1;
    }
    t->ntables = 1;
    return 0;
}

void agx_avd_mt_fini(struct agx_avd_mtree *t)
{
    unsigned i, j;
    if (!t->ops)
        return;
    for (i = 0; i < AGX_AVD_MT_L1; i++) {
        struct agx_avd_ml1 *l = &t->l1[i];
        if (l->leaf) {
            for (j = 0; j < AGX_AVD_MT_ENT; j++)
                if (l->leaf[j].va)
                    t->ops->tbl_free(t->ops->ctx, l->leaf[j].va, l->leaf[j].pa);
            t->ops->mem_free(t->ops->ctx, l->leaf, AGX_AVD_MT_ENT * sizeof(l->leaf[0]));
        }
        if (l->t.va)
            t->ops->tbl_free(t->ops->ctx, l->t.va, l->t.pa);
    }
    if (t->root.va)
        t->ops->tbl_free(t->ops->ctx, t->root.va, t->root.pa);
    mzero(t, sizeof(*t));
}

uint32_t agx_avd_mt_ttbr(const struct agx_avd_mtree *t) { return avd_dart_ttbr(t->root.pa); }

static int new_tbl(struct agx_avd_mtree *t, struct agx_avd_mtbl *o)
{
    o->va = t->ops->tbl_alloc(t->ops->ctx, &o->pa);
    if (!o->va)
        return -2;
    if ((o->pa & PGM) || o->pa >= AGX_AVD_MT_VA_LIMIT) {
        t->ops->tbl_free(t->ops->ctx, o->va, o->pa);
        o->va = 0;
        return -2;
    }
    t->ntables++;
    return 0;
}

/* the leaf entry of va; create = make the missing tables. NULL = absent (or no memory when creating: *nomem) */
static uint64_t *slot(struct agx_avd_mtree *t, uint64_t va, int create, int *nomem)
{
    struct agx_avd_ml1 *l = &t->l1[(va >> 36) & (AGX_AVD_MT_L1 - 1)];
    unsigned i2 = (unsigned)((va >> 25) & (AGX_AVD_MT_ENT - 1));
    if (!l->t.va) {
        if (!create)
            return 0;
        if (new_tbl(t, &l->t)) {
            *nomem = 1;
            return 0;
        }
        t->root.va[(va >> 36) & (AGX_AVD_MT_L1 - 1)] = avd_dart_pte_table(l->t.pa); /* child zeroed and complete before the parent points at it */
    }
    if (!l->leaf) {
        if (!create)
            return 0;
        l->leaf = t->ops->mem_alloc(t->ops->ctx, AGX_AVD_MT_ENT * sizeof(l->leaf[0]));
        if (!l->leaf) {
            *nomem = 1;
            return 0;
        }
    }
    if (!l->leaf[i2].va) {
        if (!create)
            return 0;
        if (new_tbl(t, &l->leaf[i2])) {
            *nomem = 1;
            return 0;
        }
        l->t.va[i2] = avd_dart_pte_table(l->leaf[i2].pa);
    }
    return &l->leaf[i2].va[(va >> 14) & (AGX_AVD_MT_ENT - 1)];
}

int agx_avd_mt_set(struct agx_avd_mtree *t, uint64_t va, uint64_t pa, int *changed)
{
    int nomem = 0;
    uint64_t *e;
    if (!t->root.va || (va & PGM) || va >= AGX_AVD_MT_VA_LIMIT || (pa != AGX_AVD_MT_NONE && ((pa & PGM) || pa >= AGX_AVD_MT_VA_LIMIT)))
        return -1;
    e = slot(t, va, pa != AGX_AVD_MT_NONE, &nomem);
    if (!e) {
        if (nomem) {
            t->n_nomem++;
            return -2;
        }
        return 0; /* unmap of a page whose tables do not exist */
    }
    if (pa == AGX_AVD_MT_NONE) {
        if (*e & PTE_VALID) {
            *e = 0;
            t->npages--;
            t->n_unmap++;
            *changed = 1;
        }
        return 0;
    }
    if (*e & PTE_VALID) {
        if (pte_pa(*e) == pa)
            return 0;
        *e = avd_dart_pte_leaf(pa);
        t->n_replace++;
        *changed = 1;
        return 0;
    }
    *e = avd_dart_pte_leaf(pa);
    t->npages++;
    t->n_map++;
    return 0;
}

int agx_avd_mt_get(const struct agx_avd_mtree *t, uint64_t va, uint64_t *pa)
{
    const struct agx_avd_ml1 *l;
    const struct agx_avd_mtbl *lf;
    uint64_t e;
    if (!t->root.va || va >= AGX_AVD_MT_VA_LIMIT)
        return -1;
    l = &t->l1[(va >> 36) & (AGX_AVD_MT_L1 - 1)];
    if (!l->t.va || !l->leaf)
        return -1;
    lf = &l->leaf[(va >> 25) & (AGX_AVD_MT_ENT - 1)];
    if (!lf->va)
        return -1;
    e = lf->va[(va >> 14) & (AGX_AVD_MT_ENT - 1)];
    if (!(e & PTE_VALID))
        return -1;
    *pa = pte_pa(e) | (va & PGM);
    return 0;
}

/* unmap every valid page of [a, b) (page aligned), walking only the tables that exist; the kernel range is skipped */
static void clear_range(struct agx_avd_mtree *t, uint64_t a, uint64_t b, int *changed)
{
    uint64_t p = a;
    while (p < b) {
        struct agx_avd_ml1 *l;
        struct agx_avd_mtbl *lf;
        uint64_t *e;
        if (in_kernel(p)) {
            p = AGX_AVD_KVA_BASE + AGX_AVD_KVA_SIZE;
            continue;
        }
        l = &t->l1[(p >> 36) & (AGX_AVD_MT_L1 - 1)];
        if (!l->t.va || !l->leaf) {
            p = (p | ((1ull << 36) - 1)) + 1;
            continue;
        }
        lf = &l->leaf[(p >> 25) & (AGX_AVD_MT_ENT - 1)];
        if (!lf->va) {
            p = (p | ((1ull << 25) - 1)) + 1;
            continue;
        }
        e = &lf->va[(p >> 14) & (AGX_AVD_MT_ENT - 1)];
        if (*e & PTE_VALID) {
            *e = 0;
            t->npages--;
            t->n_unmap++;
            *changed = 1;
        }
        p += AGX_AVD_MT_PG;
    }
}

int agx_avd_mt_sync(struct agx_avd_mtree *t, uint64_t va, uint64_t bytes, agx_avd_find_fn find, void *fctx, int *changed)
{
    uint64_t p, end;
    int rc = 0;
    if (!t->root.va || !bytes || va >= AGX_AVD_MT_VA_LIMIT)
        return t->root.va ? 0 : -1;
    end = (bytes > AGX_AVD_MT_VA_LIMIT - va) ? AGX_AVD_MT_VA_LIMIT : ((va + bytes + PGM) & ~PGM);
    p = va & ~PGM;
    while (p < end) {
        struct agx_avd_ext e;
        uint64_t next = AGX_AVD_MT_NONE;
        if (in_kernel(p)) {
            p = AGX_AVD_KVA_BASE + AGX_AVD_KVA_SIZE;
            continue;
        }
        if (find(fctx, p, &e, &next)) {
            uint64_t pa = e.pa + (p - e.va);
            if (p >= e.va && p + AGX_AVD_MT_PG <= e.va + e.bytes && !(pa & PGM)) {
                if (agx_avd_mt_set(t, p, pa, changed) == -2)
                    rc = -2;
            } else {
                t->n_part++;
                (void)agx_avd_mt_set(t, p, AGX_AVD_MT_NONE, changed);
            }
            p += AGX_AVD_MT_PG;
            continue;
        }
        {   /* nothing at p: clear up to the page holding the next extent's start */
            uint64_t stop = (next == AGX_AVD_MT_NONE || next >= end) ? end : (next & ~PGM);
            if (stop <= p)
                stop = p + AGX_AVD_MT_PG; /* the next extent starts inside this page: the page is only partly covered */
            if (stop > end)
                stop = end;
            clear_range(t, p, stop, changed);
            p = stop;
        }
    }
    return rc;
}

int agx_avd_mt_map_kernel(struct agx_avd_mtree *t, uint64_t kva, uint64_t pa, uint64_t bytes)
{
    uint64_t o;
    int ch = 0;
    if (!in_kernel(kva) || !bytes || (bytes & PGM) || bytes > AGX_AVD_KVA_SIZE - (kva - AGX_AVD_KVA_BASE))
        return -1;
    for (o = 0; o < bytes; o += AGX_AVD_MT_PG) {
        int r = agx_avd_mt_set(t, kva + o, pa + o, &ch);
        if (r)
            return r;
    }
    return 0;
}

/* ---- job ---- */

uint32_t agx_avd_h264_parse(const void *priv, uint32_t len, struct agx_avd_h264_view *v)
{
    const uint8_t *p = priv, *h;
    uint32_t i, k, nr, total;
    uint64_t sum = 0;
    mzero(v, sizeof(*v));
    if (!p || len < AGX_AVD_JOB_HDR_BYTES + AGX_AVD_H264_HDR_BYTES)
        return AGX_AVD_JOB_E_SHORT;
    if (ld32(p) != AGX_AVD_JOB_MAGIC)
        return AGX_AVD_JOB_E_MAGIC;
    if (ld32(p + 4) != AGX_AVD_JOB_VERSION)
        return AGX_AVD_JOB_E_VERSION;
    if (ld32(p + 8) != len || len > AGX_AVD_JOB_PRIV_MAX)
        return AGX_AVD_JOB_E_SIZE;
    if (ld32(p + 12) != AGX_AVD_CODEC_H264)
        return AGX_AVD_JOB_E_CODEC;
    h = p + AGX_AVD_JOB_HDR_BYTES;
    v->h.head_bytes = ld32(h);
    v->h.n_slices = ld32(h + 4);
    v->h.n_wu = ld32(h + 8);
    v->h.n_ranges = nr = ld32(h + 12);
    v->h.bs_va = ld64(h + 16);
    v->h.bs_bytes = ld32(h + 24);
    v->h.reserved0 = ld32(h + 28);
    v->h.status_va = ld64(h + 32);
    v->h.cookie = ld64(h + 40);
    for (k = 0; k < 4; k++)
        v->h.reserved[k] = ld32(h + 48 + 4 * k);
    if (v->h.head_bytes != AGX_AVD_H264_HEAD || v->h.n_slices < 1 || v->h.n_slices > AGX_AVD_H264_SLICES_MAX || v->h.n_wu < 1 ||
        v->h.n_wu > AGX_AVD_H264_WU_MAX || nr > AGX_AVD_RANGES_MAX || v->h.reserved0 || v->h.reserved[0] || v->h.reserved[1] || v->h.reserved[2] ||
        v->h.reserved[3] || ld32(p + 20) || ld32(p + 24) || ld32(p + 28))
        return AGX_AVD_JOB_E_LAYOUT;
    total = AGX_AVD_H264_BYTES(nr, v->h.n_slices, v->h.n_wu); /* <= 32+64+256+0x918+900*0x3bc+3000*0x2c: no overflow in 32 bits */
    if (total != len)
        return AGX_AVD_JOB_E_LAYOUT;
    if (!v->h.bs_bytes || v->h.bs_bytes > AGX_AVD_BS_MAX || v->h.bs_va >= AGX_AVD_MT_VA_LIMIT || v->h.bs_bytes > AGX_AVD_MT_VA_LIMIT - v->h.bs_va)
        return AGX_AVD_JOB_E_BITSTREAM;
    if (v->h.status_va && !agx_avd_status_va_ok(v->h.status_va))
        return AGX_AVD_JOB_E_STATUS_VA;
    for (i = 0; i < nr; i++) {
        const uint8_t *r = h + AGX_AVD_H264_HDR_BYTES + 16u * i;
        v->r[i].va = ld64(r);
        v->r[i].bytes = ld32(r + 8);
        v->r[i].flags = ld32(r + 12);
        if (!v->r[i].bytes || !(v->r[i].flags & 3u) || (v->r[i].flags & ~3u) || v->r[i].va >= AGX_AVD_MT_VA_LIMIT || v->r[i].bytes > AGX_AVD_MT_VA_LIMIT - v->r[i].va)
            return AGX_AVD_JOB_E_RANGE;
        sum += v->r[i].bytes;
    }
    if (sum > AGX_AVD_RANGE_BYTES_MAX)
        return AGX_AVD_JOB_E_RANGE;
    v->ranges = v->r;
    v->head = h + AGX_AVD_H264_HDR_BYTES + 16u * nr;
    v->slices = v->head + AGX_AVD_H264_HEAD;
    v->wu = v->slices + v->h.n_slices * AGX_AVD_H264_SLICE;
    return AGX_AVD_JOB_OK;
}

uint32_t agx_avd_h264_build(const struct agx_avd_h264_view *v, uint8_t *fp, uint32_t *dirty_head, uint32_t *dirty_wu, uint32_t seq,
                            int (*mapped)(void *ctx, uint64_t va, uint64_t bytes), void *ctx, const char **msg)
{
    uint64_t fifo[AGX_AVD_KFIFO_N];
    const char *why;
    uint32_t i, hb = AGX_AVD_H264_HEAD + v->h.n_slices * AGX_AVD_H264_SLICE, wb = v->h.n_wu * AGX_AVD_H264_WU;
    if (msg)
        *msg = 0;
    if (*dirty_head > AGX_AVD_H264_WU_BASE || *dirty_wu > AGX_AVD_KFP_BYTES - AGX_AVD_H264_WU_BASE)
        return AGX_AVD_JOB_E_LAYOUT;
    mzero(fp, *dirty_head);
    mzero(fp + AGX_AVD_H264_WU_BASE, *dirty_wu);
    mcopy(fp, v->head, AGX_AVD_H264_HEAD);
    mcopy(fp + AGX_AVD_H264_HEAD, v->slices, (size_t)v->h.n_slices * AGX_AVD_H264_SLICE);
    mcopy(fp + AGX_AVD_H264_WU_BASE, v->wu, wb);
    *dirty_head = hb;
    *dirty_wu = wb;
    if (ld16(fp + 0x1a) != v->h.n_slices || ld16(fp + 0x1c) != v->h.n_wu || ld16(fp + 0x1e) != 0 || ld32(fp + 0x24) != 0) {
        if (msg)
            *msg = "fp u16 0x1a / 0x1c differ from n_slices / n_wu, or 0x1e / 0x24 are not 0";
        return AGX_AVD_JOB_E_FP;
    }
    if (fp[0x450]) {
        if (msg)
            *msg = "fp 0x450 (DRM) is not 0";
        return AGX_AVD_JOB_E_DRM;
    }
    st32(fp + 4, 1); /* codec AVC */
    for (i = 0; i < AGX_AVD_KFIFO_N; i++)
        fifo[i] = AGX_AVD_KVA_FIFO(i);
    avd_fp_set_fifos(fp, fifo, AGX_AVD_KFIFO_BYTES);
    avd_fix_pio(fp, seq & 0x3f);
    why = avd_fp_validate(fp, AVD_FP_MAX, v->h.bs_bytes);
    if (why) {
        if (msg)
            *msg = why;
        return AGX_AVD_JOB_E_FP;
    }
    if (!mapped(ctx, v->h.bs_va, v->h.bs_bytes) || in_kernel(v->h.bs_va) || in_kernel(v->h.bs_va + v->h.bs_bytes - 1)) {
        if (msg)
            *msg = "the bitstream range is not mapped in the process";
        return AGX_AVD_JOB_E_BITSTREAM;
    }
    why = avd_fp_va_check(fp, AVD_FP_MAX, AGX_AVD_KVA_BASE, AGX_AVD_KVA_SIZE, v->h.bs_va, v->h.bs_bytes, mapped, ctx);
    if (why) {
        if (msg)
            *msg = why;
        return AGX_AVD_JOB_E_VA;
    }
    return AGX_AVD_JOB_OK;
}

int agx_avd_covered(agx_avd_find_fn find, void *fctx, uint64_t va, uint64_t bytes)
{
    uint64_t end;
    if (!bytes || va >= AGX_AVD_MT_VA_LIMIT || bytes > AGX_AVD_MT_VA_LIMIT - va)
        return 0;
    end = va + bytes;
    while (va < end) {
        struct agx_avd_ext e;
        uint64_t next;
        if (!find(fctx, va, &e, &next) || e.va + e.bytes <= va)
            return 0;
        va = e.va + e.bytes;
    }
    return 1;
}

int agx_avd_mapped(void *mapctx, uint64_t va, uint64_t bytes)
{
    const struct agx_avd_mapctx *m = mapctx;
    return agx_avd_covered(m->find, m->ctx, va, bytes);
}

int agx_avd_status_va_ok(uint64_t va) { return va && !(va & 7) && (va & 0xfff) + sizeof(struct agx_avd_status) <= 0x1000 && va < AGX_AVD_MT_VA_LIMIT && !in_kernel(va); }

void agx_avd_status_fill(struct agx_avd_status *s, uint32_t fence, uint64_t cookie, uint32_t refused_why, uint32_t core_st, uint32_t ack, const uint32_t *reply,
                         uint32_t seq, uint32_t decode_us)
{
    uint32_t i;
    mzero(s, sizeof(*s));
    s->magic = AGX_AVD_STATUS_MAGIC;
    s->fence = fence;
    s->cookie = cookie;
    s->ack = reply ? ack : 0xffffffffu;
    s->seq = seq;
    s->decode_us = decode_us;
    if (reply) {
        s->err_status = reply[6];
        for (i = 0; i < 6; i++)
            s->reply[i] = reply[i];
    }
    if (refused_why) {
        s->status = AGX_AVD_ST_REFUSED;
        s->why = refused_why;
    } else if (core_st == AVD_ST_OK) {
        s->status = ack == 1 ? AGX_AVD_ST_OK_INFO : AGX_AVD_ST_OK;
    } else if (core_st == AVD_ST_REPLY && reply && ack >= 2 && ack <= 5) {
        s->status = ack == 2 ? AGX_AVD_ST_FAILED : ack == 4 ? AGX_AVD_ST_DISCARDED : AGX_AVD_ST_FATAL;
    } else if (core_st == AVD_ST_TIMEOUT) {
        s->status = AGX_AVD_ST_TIMEOUT;
    } else {
        s->status = AGX_AVD_ST_HWERR;
        s->why = core_st;
    }
}
