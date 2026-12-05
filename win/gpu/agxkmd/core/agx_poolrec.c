/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pool free list across an in-place replace: see agx_poolrec.h and STALL.md. */
#include "agx_poolrec.h"
#include "agx_uat.h"
#include "agx_render.h"

static uint32_t rec_crc(const struct agx_poolrec *r)
{
    const uint8_t *p = (const uint8_t *)r;
    uint32_t h = 0x811c9dc5u;

    for (size_t i = 0; i < sizeof *r; i++) {
        uint8_t b = p[i];

        if (i >= offsetof(struct agx_poolrec, crc) && i < offsetof(struct agx_poolrec, crc) + sizeof r->crc)
            b = 0;
        h = (h ^ b) * 0x01000193u;
    }
    return h;
}

static void sort_off(struct agx_poolrec_ext *e, unsigned n)
{
    for (unsigned i = 1; i < n; i++) {
        struct agx_poolrec_ext k = e[i];
        unsigned j = i;

        for (; j > 0 && e[j - 1].off > k.off; j--)
            e[j] = e[j - 1];
        e[j] = k;
    }
}

uint64_t agx_poolrec_bytes(const struct agx_poolrec_ext *e, unsigned n)
{
    uint64_t s = 0;

    for (unsigned i = 0; i < n; i++)
        s += e[i].bytes;
    return s;
}

void agx_poolrec_build(struct agx_poolrec *r, uint32_t detach_count, uint64_t pool_pa, uint64_t pool_bytes, uint64_t used, uint64_t high, const struct agx_poolrec_ext *fr, unsigned n)
{
    uint8_t *p = (uint8_t *)r;

    for (size_t i = 0; i < sizeof *r; i++)
        p[i] = 0;
    r->magic = AGX_POOLREC_MAGIC;
    r->version = AGX_POOLREC_VERSION;
    r->size = (uint32_t)sizeof *r;
    r->detach_count = detach_count;
    r->pool_pa = pool_pa;
    r->pool_bytes = pool_bytes;
    r->used = used;
    r->high = high;
    for (unsigned i = 0; i < n; i++) {
        if (fr[i].bytes == 0)
            continue;
        if (r->n < AGX_POOLREC_MAX) {
            r->e[r->n++] = fr[i];
            continue;
        }
        /* full: keep the larger one */
        unsigned m = 0;

        for (unsigned k = 1; k < r->n; k++)
            if (r->e[k].bytes < r->e[m].bytes)
                m = k;
        r->dropped++;
        if (r->e[m].bytes < fr[i].bytes) {
            r->dropped_bytes += r->e[m].bytes;
            r->e[m] = fr[i];
        } else {
            r->dropped_bytes += fr[i].bytes;
        }
    }
    sort_off(r->e, r->n);
    r->crc = rec_crc(r);
}

void agx_poolrec_cut(struct agx_poolrec_ext *e, unsigned *n, unsigned cap, uint64_t off, uint64_t bytes)
{
    const uint64_t end = off + bytes;

    if (bytes == 0 || end < off)
        return;
    for (unsigned i = 0; i < *n;) {
        const uint64_t a = e[i].off, b = e[i].off + e[i].bytes;

        if (b <= off || a >= end) {
            i++;
            continue;
        }
        if (a >= off && b <= end) { /* covered: drop it */
            for (unsigned k = i + 1; k < *n; k++)
                e[k - 1] = e[k];
            (*n)--;
            continue;
        }
        if (a < off && b > end) { /* the cut is inside: two pieces */
            if (*n < cap) {
                for (unsigned k = *n; k > i + 1; k--)
                    e[k] = e[k - 1];
                (*n)++;
                e[i].bytes = off - a;
                e[i + 1].off = end;
                e[i + 1].bytes = b - end;
                i += 2;
            } else if (off - a >= b - end) {
                e[i].bytes = off - a;
                i++;
            } else {
                e[i].off = end;
                e[i].bytes = b - end;
                i++;
            }
            continue;
        }
        if (a < off) /* the cut takes the tail */
            e[i].bytes = off - a;
        else {       /* the cut takes the head */
            e[i].off = end;
            e[i].bytes = b - end;
        }
        i++;
    }
}

/* one PA range of the descriptor, as pool offsets */
static uint64_t cut_pa(struct agx_poolrec_ext *e, unsigned *n, unsigned cap, const struct agx_desc *d, uint64_t pa, uint64_t bytes)
{
    uint64_t lo, hi, before;

    if (pa == 0 || bytes == 0)
        return 0;
    if (pa + bytes <= d->pool_pa || pa >= d->pool_pa + d->pool_bytes)
        return 0;
    lo = pa > d->pool_pa ? pa - d->pool_pa : 0;
    hi = pa + bytes - d->pool_pa;
    if (hi > d->pool_bytes)
        hi = d->pool_bytes;
    before = agx_poolrec_bytes(e, *n);
    agx_poolrec_cut(e, n, cap, lo, hi - lo);
    return before - agx_poolrec_bytes(e, *n);
}

static uint64_t cut_buf(struct agx_poolrec_ext *e, unsigned *n, unsigned cap, const struct agx_desc *d, const struct agx_desc_buf *b)
{
    return cut_pa(e, n, cap, d, b->pa, b->bytes);
}

uint64_t agx_poolrec_cut_refs(struct agx_poolrec_ext *e, unsigned *n, unsigned cap, const struct agx_desc *d, const struct agx_desc_rslots *rs)
{
    uint64_t gone = 0;
    unsigned i, k;

    for (i = 0; i < d->fw_n_res && i < AGX_DESC_MAX_RES; i++)
        gone += cut_buf(e, n, cap, d, &d->fw_res[i]);
    if (d->fw_has_block1)
        gone += cut_buf(e, n, cap, d, &d->fw_block1);
    gone += cut_pa(e, n, cap, d, d->uat_gptbat_pa, AGX_UAT_PAGE);
    gone += cut_pa(e, n, cap, d, d->uat_root_pa[0], AGX_UAT_PAGE);
    gone += cut_pa(e, n, cap, d, d->uat_root_pa[1], AGX_UAT_PAGE);
    gone += cut_pa(e, n, cap, d, d->uat_shl2_pa, AGX_UAT_PAGE);
    gone += cut_pa(e, n, cap, d, d->uat_shl2_l3_page_pa, AGX_UAT_PAGE);
    gone += cut_pa(e, n, cap, d, d->uat_shl2_l3_pa_page_pa, AGX_UAT_PAGE);
    for (i = 0; i < d->uat_n_mirror && i < AGX_DESC_MAX_MIRROR; i++)
        gone += cut_pa(e, n, cap, d, d->uat_mirror[i].pa, AGX_UAT_PAGE);
    for (i = 0; i < d->mm_n && i < AGX_DESC_MAX_EXT; i++)
        gone += cut_pa(e, n, cap, d, d->mm_ext[i].pa, d->mm_ext[i].len);
    for (k = 0; k < 2; k++)
        for (i = 0; i < AGX_RTKIT_NSHMEM; i++) {
            const struct agx_desc_shmem *s = &d->role[k].shmem[i];

            gone += cut_pa(e, n, cap, d, s->pa, s->map_bytes > s->bytes ? s->map_bytes : s->bytes);
        }
    for (i = 0; i < d->ksm_n && i < AGX_DESC_MAX_KSM; i++)
        gone += cut_buf(e, n, cap, d, &d->ksm_b[i]);
    gone += cut_buf(e, n, cap, d, &d->ksm_low);
    gone += cut_buf(e, n, cap, d, &d->ksm_rtb);
    for (i = 0; i < AGX_DESC_MAX_RB; i++)
        gone += cut_buf(e, n, cap, d, &d->rnd_b[i]);
    gone += cut_pa(e, n, cap, d, d->arena_pa, AGX_RPL_ARENA_BYTES);
    if (d->own_have)
        gone += cut_pa(e, n, cap, d, d->own_pa, d->own_bytes);
    gone += cut_pa(e, n, cap, d, d->rslot_pa, d->rslot_bytes);
    if (rs != NULL && rs->magic == AGX_DESC_RSLOTS_MAGIC)
        for (k = 0; k < AGX_DESC_MAX_RSLOT; k++) {
            const struct agx_desc_rslot *o = &rs->s[k];

            if (!o->used)
                continue;
            for (i = 0; i < AGX_DESC_RSLOT_RB; i++)
                gone += cut_buf(e, n, cap, d, &o->b[i]);
            gone += cut_pa(e, n, cap, d, o->uat_root_pa, AGX_UAT_PAGE);
            gone += cut_pa(e, n, cap, d, o->out_pa, o->out_bytes);
            for (i = 0; i < o->n_mirror && i < 64u; i++)
                gone += cut_pa(e, n, cap, d, o->mir[i].pa, AGX_UAT_PAGE);
        }
    return gone;
}

unsigned agx_poolrec_take(const struct agx_poolrec *r, const struct agx_desc *d, uint64_t resume, struct agx_poolrec_ext *out, unsigned cap, const char **why)
{
    unsigned n = 0;
    uint64_t prev_end = 0;

    *why = NULL;
    if (r == NULL || d == NULL || cap < AGX_POOLREC_MAX + 1u)
        *why = "no record";
    else if (r->magic != AGX_POOLREC_MAGIC)
        *why = "no record (magic)";
    else if (r->version != AGX_POOLREC_VERSION || r->size != sizeof *r)
        *why = "another record version";
    else if (r->crc != rec_crc(r))
        *why = "checksum";
    else if (r->detach_count != d->detach_count)
        *why = "written by another detach";
    else if (r->pool_pa != d->pool_pa || r->pool_bytes != d->pool_bytes || r->used != d->pool_used || r->high != d->pool_high)
        *why = "another pool state than the descriptor's";
    else if (r->n > AGX_POOLREC_MAX || r->used > resume || resume > d->pool_bytes)
        *why = "bounds";
    if (*why != NULL)
        return 0;
    for (unsigned i = 0; i < r->n; i++) {
        const struct agx_poolrec_ext *e = &r->e[i];

        if (e->bytes == 0 || e->off < prev_end || e->off + e->bytes < e->off || e->off + e->bytes > r->used) {
            *why = "an extent overlaps another or lies above the recorded bump pointer";
            return 0;
        }
        prev_end = e->off + e->bytes;
        out[n++] = *e;
    }
    if (r->used < resume) /* the newest blocks the old instance freed (the bump pointer went back) and anything between used and high */
        out[n++] = (struct agx_poolrec_ext){r->used, resume - r->used};
    return n;
}
