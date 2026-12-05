/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See agx_mmmodel.h. */
#include "agx_mmmodel.h"

_Bool agx_mm_model_get(unsigned model, struct agx_mm_model *m)
{
    *m = (struct agx_mm_model){0};
    m->model = model;
    switch (model) {
    case AGX_MM_MODEL_PHYS:
        return 1;
    case AGX_MM_MODEL_GPUMMU3:
        /* the shape of the UAT (MEMORY-MODEL.md section 2): leaf 13 bits of 4 KB entries = 32 MiB = one UAT leaf table (2048 x 16 KiB), its 64 KB-entry table 512 entries = 4096 bytes; level 1 = the UAT PDE level
         * (11 bits, VA[35:25]); root = the UAT root (6 bits, VA[41:36]). 12 + 13 + 11 + 6 = 42 = the user half (bank 0) */
        m->gpummu = 1;
        m->va_bits = 42;
        m->levels = 3;
        m->leaf64_bytes = 4096;
        m->lv[0] = (struct agx_mm_level_desc){13, AGX_MM_SEG_ID, AGX_MM_SEG_ID, (1u << 13) * AGX_MM_PTE_BYTES, 0};
        m->lv[1] = (struct agx_mm_level_desc){11, AGX_MM_SEG_ID, AGX_MM_SEG_ID, (1u << 11) * AGX_MM_PTE_BYTES, 0};
        m->lv[2] = (struct agx_mm_level_desc){6, AGX_MM_SEG_ID, AGX_MM_SEG_ID, 4096, 0}; /* 64 entries x 8 = 512 bytes, declared as one CPU page */
        return 1;
    case AGX_MM_MODEL_GPUMMU2:
        /* leaf + a resizable root: 12 + 13 + 17 = 42 */
        m->gpummu = 1;
        m->va_bits = 42;
        m->levels = 2;
        m->leaf64_bytes = 4096;
        m->root_resizable = 1;
        m->lv[0] = (struct agx_mm_level_desc){13, AGX_MM_SEG_ID, AGX_MM_SEG_ID, (1u << 13) * AGX_MM_PTE_BYTES, 0};
        m->lv[1] = (struct agx_mm_level_desc){17, AGX_MM_SEG_ID, AGX_MM_SEG_ID, (1u << 17) * AGX_MM_PTE_BYTES, 0};
        return 1;
    default:
        m->model = 0;
        return 0;
    }
}

unsigned agx_mm_root_size(const struct agx_mm_model *m, unsigned requested, unsigned *entries)
{
    unsigned n, bytes;

    if (m->levels == 3) {
        *entries = 1u << m->lv[2].index_bits;
        return m->lv[2].size_bytes;
    }
    if (m->levels == 2) {
        const unsigned max = 1u << m->lv[1].index_bits;

        n = requested == 0 || requested > max ? max : requested;
        bytes = (n * AGX_MM_PTE_BYTES + 4095u) & ~4095u;
        *entries = n;
        return bytes;
    }
    *entries = 0;
    return 0;
}

/* ---- paging-buffer log ------------------------------------------------------------------------------------------------------------------------ */
void agx_pblog_init(struct agx_pblog *l)
{
    *l = (struct agx_pblog){0};
}

static const char *const k_op_names[] = {"TRANSFER", "FILL", "DISCARD_CONTENT", "READ_PHYSICAL", "WRITE_PHYSICAL", "MAP_APERTURE_SEGMENT", "UNMAP_APERTURE_SEGMENT", "SPECIAL_LOCK_TRANSFER",
                                         "VIRTUAL_TRANSFER", "VIRTUAL_FILL", "INIT_CONTEXT_RESOURCE", "UPDATE_PAGE_TABLE", "FLUSH_TLB", "UPDATE_CONTEXT_ALLOCATION", "COPY_PAGE_TABLE_ENTRIES",
                                         "NOTIFY_RESIDENCY", "SIGNAL_MONITORED_FENCE", "MAP_APERTURE_SEGMENT2", "NOTIFY_FENCE_RESIDENCY", "MAP_MMU", "UNMAP_MMU", "NOTIFY_RESIDENCY2", "RESERVED22",
                                         "TRANSFER2", "FILL2", "DISCARD_CONTENT2"};

const char *agx_pb_op_name(unsigned op)
{
    return op < sizeof k_op_names / sizeof k_op_names[0] ? k_op_names[op] : "UNKNOWN";
}

unsigned agx_pblog_note(struct agx_pblog *l, unsigned op)
{
    if (op >= AGX_PBLOG_TYPES) {
        l->other++;
        return l->other;
    }
    return ++l->count[op];
}

_Bool agx_pblog_emit(agx_os *os, struct agx_pblog *l, const struct agx_pb_rec *r)
{
    const unsigned n = agx_pblog_note(l, r->op);
    const char *pre;

    if (r->op >= AGX_PBLOG_TYPES || n > AGX_PBLOG_FIRST)
        return 0;
    pre = n <= AGX_PBLOG_PLOG ? "agxkmd: PB" : "agxkmd-pb: PB";
    if (r->op == 11) {
        agx_log(os, "%s %u %s #%u mp=%u lvl=%u proc=%s mode=%u start=%u num=%u flags=0x%x (64k=%u rep=%u init=%u evict=%u) va=0x%llx tbl=0x%llx:0x%llx e0=%llx:%llx eN=%llx:%llx p64=%u\n", pre, r->op, agx_pb_op_name(r->op), n,
                r->multipass, r->level, r->system_proc ? "sys" : "usr", r->update_mode, r->start_index, r->num, r->flags, r->use64k, r->repeat, r->initial, r->notify_evict,
                (unsigned long long)r->first_pte_va, (unsigned long long)r->table_addr, (unsigned long long)r->table_addr1, (unsigned long long)r->pte_flags0, (unsigned long long)r->pte_addr0, (unsigned long long)r->pte_flags_n,
                (unsigned long long)r->pte_addr_n, r->have64);
    } else {
        agx_log(os, "%s %u %s #%u mp=%u seg %u->%u src=0x%llx dst=0x%llx size=0x%llx off=0x%llx fill=0x%x xf=0x%x\n", pre, r->op, agx_pb_op_name(r->op), n, r->multipass, r->seg_src, r->seg_dst,
                (unsigned long long)r->addr_src, (unsigned long long)r->addr_dst, (unsigned long long)r->size, (unsigned long long)r->offset, r->fill_pattern, r->xflags);
    }
    return 1;
}

void agx_pblog_emit_disp(agx_os *os, struct agx_pblog *l, const struct agx_pb_rec *r)
{
    const unsigned n = agx_pblog_note(l, r->op);

    if (r->op == 11)
        agx_log(os, "agxkmd: PB-disp %u %s #%u h=%p mp=%u lvl=%u proc=%s mode=%u start=%u num=%u flags=0x%x (64k=%u rep=%u init=%u evict=%u) va=0x%llx e0=%llx:%llx eN=%llx:%llx\n", r->op,
                agx_pb_op_name(r->op), n, r->h, r->multipass, r->level, r->system_proc ? "sys" : "usr", r->update_mode, r->start_index, r->num, r->flags, r->use64k, r->repeat, r->initial, r->notify_evict,
                (unsigned long long)r->first_pte_va, (unsigned long long)r->pte_flags0, (unsigned long long)r->pte_addr0, (unsigned long long)r->pte_flags_n, (unsigned long long)r->pte_addr_n);
    else
        agx_log(os, "agxkmd: PB-disp %u %s #%u h=%p mp=%u seg %u->%u src=0x%llx dst=0x%llx size=0x%llx off=0x%llx fill=0x%x xf=0x%x\n", r->op, agx_pb_op_name(r->op), n, r->h, r->multipass, r->seg_src,
                r->seg_dst, (unsigned long long)r->addr_src, (unsigned long long)r->addr_dst, (unsigned long long)r->size, (unsigned long long)r->offset, r->fill_pattern, r->xflags);
}

void agx_pblog_summary(agx_os *os, const struct agx_pblog *l)
{
    for (unsigned op = 0; op < AGX_PBLOG_TYPES; op++)
        if (l->count[op])
            agx_log(os, "agxkmd: PB totals: op %u %s x%u%s\n", op, agx_pb_op_name(op), l->count[op], l->count[op] > AGX_PBLOG_FIRST ? " (the rest only counted)" : "");
    if (l->other)
        agx_log(os, "agxkmd: PB totals: operations >= %u x%u\n", AGX_PBLOG_TYPES, l->other);
}

/* ---- software page table ---------------------------------------------------------------------------------------------------------------------- */
agx_status agx_swpt_init(struct agx_swpt *t, agx_os *os, uint64_t va_bytes, const struct agx_xl_seg *seg, unsigned nseg, _Bool addr_is_pfn)
{
    uint64_t *p;
    uint64_t n = va_bytes >> 12;

    *t = (struct agx_swpt){.os = os, .seg = seg, .nseg = nseg, .addr_is_pfn = addr_is_pfn};
    if (n == 0)
        return AGX_EINVAL;
    p = os->alloc_pool ? os->alloc_pool(os, (size_t)(n * sizeof(uint64_t))) : NULL;
    if (p == NULL)
        return AGX_ENOMEM;
    for (uint64_t i = 0; i < n; i++)
        p[i] = 0;
    t->pa = p;
    t->entries = n;
    t->va_bytes = va_bytes;
    return AGX_OK;
}

void agx_swpt_free(struct agx_swpt *t)
{
    if (t->pa != NULL && t->os->free_pool)
        t->os->free_pool(t->os, t->pa, (size_t)(t->entries * sizeof(uint64_t)));
    t->pa = NULL;
    t->entries = 0;
}

static _Bool swpt_resolve(const struct agx_swpt *t, const struct agx_xl_pte *e, uint64_t bytes, uint64_t *pa)
{
    uint64_t a = t->addr_is_pfn ? e->page_addr << 12 : e->page_addr;

    if (e->segment == 0) {
        *pa = a;
        return 1;
    }
    if (e->segment > t->nseg)
        return 0;
    const struct agx_xl_seg *s = &t->seg[e->segment - 1];

    /* M2-PREP 45: the same rule as agx_ptxlat.c: dxgkrnl hands PageAddress of a segment entry as the OFFSET inside the segment (0x70 = 0x70000), so an address below gpu_base gets the base added; without it every
     * segment entry of the paging process was refused (status 1) and VIRTUAL_FILL / VIRTUAL_TRANSFER found no VA, so fresh allocations were never zeroed */
    if (a < s->gpu_base)
        a += s->gpu_base;
    if (a < s->gpu_base || a - s->gpu_base > s->size || bytes > s->size - (a - s->gpu_base))
        return 0;
    *pa = s->pa_base + (a - s->gpu_base);
    return 1;
}

agx_status agx_swpt_update(struct agx_swpt *t, const struct agx_xl_upd *u)
{
    const uint64_t esz = u->use64k ? 0x10000ull : 0x1000ull;

    t->n_upd++;
    if (u->level != 0)
        return AGX_OK; /* the upper levels are not modelled (a flat table); their updates carry no VA and are not refusals */
    if (t->pa == NULL || u->e == NULL || u->num == 0 || u->first_pte_va == 0) {
        t->n_refused++;
        return AGX_EINVAL;
    }
    for (unsigned i = 0; i < u->num; i++) {
        const struct agx_xl_pte *e = &u->e[u->repeat ? 0 : i];
        const uint64_t va = u->first_pte_va + (uint64_t)i * esz;
        const uint64_t first = va >> 12, n4 = esz >> 12;
        uint64_t pa = 0;
        _Bool valid = e->valid && !e->zero;

        if (first + n4 > t->entries || (va & 0xfff) != 0) {
            t->n_refused++;
            return AGX_EINVAL;
        }
        if (valid && !swpt_resolve(t, e, esz, &pa)) {
            t->n_refused++;
            return AGX_EINVAL;
        }
        for (uint64_t k = 0; k < n4; k++)
            t->pa[first + k] = valid ? pa + (k << 12) : 0;
        if (valid)
            t->n_valid += n4;
        else
            t->n_inval += n4;
    }
    return AGX_OK;
}

_Bool agx_swpt_lookup(const struct agx_swpt *t, uint64_t va, uint64_t *pa)
{
    const uint64_t i = va >> 12;

    if (t->pa == NULL || i >= t->entries || t->pa[i] == 0)
        return 0;
    *pa = t->pa[i] + (va & 0xfff);
    return 1;
}
