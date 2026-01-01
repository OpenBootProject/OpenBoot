/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "el2_stage2.h"
#include "arm_cpu_regs.h"

#define DESC_MASK  0x3UL
#define DESC_BLOCK 0x1UL /* level 1 and 2 */
#define DESC_TABLE 0x3UL /* level 1 and 2; a level-3 page has the same bits */
#define DESC_PAGE  0x3UL
#define TABLE_ADDR GENMASK(47, 12)

/* Lower attributes: MemAttr [5:2], S2AP [7:6], SH [9:8], AF 10; XN is bit 54 (execute-never at EL1 and EL0). */
#define S2_XN     BIT(54)
#define S2_AF     BIT(10)
#define S2_SH_IS  (3UL << 8)
#define S2_AP_RW  (3UL << 6)
#define S2_NORMAL (S2_AF | S2_SH_IS | S2_AP_RW | (0xfUL << 2)) /* Normal, outer and inner write-back */
#define S2_DEVICE (S2_AF | S2_AP_RW | (0x1UL << 2) | S2_XN)    /* Device-nGnRE */

#define L1_SHIFT 30
#define L2_SHIFT 21
#define L3_SHIFT 12

#define IFSC_PERMISSION_MASK 0x3c /* ESR_EL2 [5:2] of a permission fault, any level */
#define IFSC_PERMISSION      0x0c
#define HPFAR_FIPA           GENMASK(43, 4) /* IPA [51:12] */
#define VECTOR_KIND          0x180          /* of the four 0x80-byte entries of a group: synchronous, IRQ, FIQ, SError */
#define VECTOR_ENTRY_MASK    0x7f           /* offset inside one 0x80-byte entry */

bool el2_s2_in_dram(u64 addr)
{
    return addr >= EL2_S2_DRAM_BASE && addr < EL2_S2_DRAM_END;
}

bool el2_s2_proxy_vector(u64 vbar, u64 vbar_ipa, u64 proxy_vbar, u32 vector, u64 *target)
{
    if (!target || vector >= 16 || (vbar & 0x7ff) || (vbar_ipa & 0x7ff) || vbar == proxy_vbar ||
        !el2_s2_in_dram(vbar_ipa))
        return false;
    *target = vbar + vector * 0x80;
    return true;
}

u64 el2_s2_hpfar_ipa(u64 hpfar)
{
    return (hpfar & HPFAR_FIPA) << 8;
}

u64 el2_par_to_ipa(u64 par, u64 va)
{
    if (par & 1)
        return 0;
    return (par & GENMASK(47, 12)) | (va & (BIT(L3_SHIFT) - 1));
}

u64 el2_s2_init(struct el2_s2 *s, void (*flush)(void))
{
    s->pool_used = 0;
    s->extra = NULL;
    s->extra_count = 0;
    s->flush = flush;
    s->clean = NULL;
    s->vbar = 0;
    s->xn = false;
    for (u64 i = 0; i < EL2_S2_L1_ENTRIES; i++) {
        u64 ipa = i << L1_SHIFT;
        u64 attrs;
        u64 *l2;

        if (ipa >= EL2_S2_DRAM_END) {
            s->l1[i] = 0;
            continue;
        }
        attrs = ipa < EL2_S2_DRAM_BASE ? S2_DEVICE : S2_NORMAL;
        l2 = s->l2[i];
        for (u64 j = 0; j < EL2_S2_TABLE_ENTRIES; j++)
            l2[j] = (ipa + (j << L2_SHIFT)) | attrs | DESC_BLOCK;
        s->l1[i] = (u64)(uintptr_t)l2 | DESC_TABLE;
    }
    return (u64)(uintptr_t)s->l1;
}

#define S2_MEMATTR            (0xfUL << 2)
#define S2_FWB_DEVICE_NGNRNE  (0x0UL << 2)
#define S2_FWB_FORCE_WB       (0x6UL << 2) /* Normal write-back, whatever stage 1 says */
#define S2_FWB_STAGE1         (0x7UL << 2) /* the stage-1 attributes, as 0xf gives them without FWB */

bool el2_s2_force_wb(struct el2_s2 *s, u64 base, u64 size)
{
    const u64 block = BIT(L2_SHIFT);

    if (s->pool_used || !size || (base | size) & (block - 1) || !el2_s2_in_dram(base) ||
        size > EL2_S2_DRAM_END - base)
        return false;
    for (u64 i = 0; i < EL2_S2_DRAM_END >> L1_SHIFT; i++)
        for (u64 j = 0; j < EL2_S2_TABLE_ENTRIES; j++) {
            u64 ipa = i << L1_SHIFT | j << L2_SHIFT;
            u64 attr = ipa < EL2_S2_DRAM_BASE ? S2_FWB_DEVICE_NGNRNE
                       : ipa >= base && ipa < base + size ? S2_FWB_FORCE_WB
                                                          : S2_FWB_STAGE1;

            s->l2[i][j] = (s->l2[i][j] & ~S2_MEMATTR) | attr;
        }
    return true;
}

#define S2_MEMATTR_NC (0x5UL << 2) /* Normal, outer and inner non-cacheable; the same encoding with and without FWB */

/* Every block of [base, base + size) is a DRAM 2 MiB block descriptor; base and size are aligned. */
static bool whole_blocks(struct el2_s2 *s, u64 base, u64 size)
{
    const u64 block = BIT(L2_SHIFT);

    if (!size || (base | size) & (block - 1) || !el2_s2_in_dram(base) || size > EL2_S2_DRAM_END - base)
        return false;
    for (u64 ipa = base; ipa < base + size; ipa += block)
        if ((s->l2[ipa >> L1_SHIFT][(ipa >> L2_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)] & DESC_MASK) != DESC_BLOCK)
            return false;
    return true;
}

bool el2_s2_force_nc(struct el2_s2 *s, u64 base, u64 size)
{
    if (!whole_blocks(s, base, size))
        return false;
    for (u64 ipa = base; ipa < base + size; ipa += BIT(L2_SHIFT)) {
        u64 *d = &s->l2[ipa >> L1_SHIFT][(ipa >> L2_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)];

        *d = (*d & ~S2_MEMATTR) | S2_MEMATTR_NC;
    }
    return true;
}

bool el2_s2_unmap(struct el2_s2 *s, u64 base, u64 size)
{
    if (!whole_blocks(s, base, size))
        return false;
    for (u64 ipa = base; ipa < base + size; ipa += BIT(L2_SHIFT))
        s->l2[ipa >> L1_SHIFT][(ipa >> L2_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)] = 0;
    return true;
}

void el2_s2_set_clean(struct el2_s2 *s, void (*clean)(const void *p, u32 size))
{
    s->clean = clean;
}

bool el2_s2_pool_fits(u64 base, u64 size, u64 win_base, u64 img_base, u64 img_size)
{
    u64 end = base + size;

    return size && !(base & (BIT(L3_SHIFT) - 1)) && end > base && base >= EL2_S2_DRAM_BASE && end <= EL2_S2_DRAM_END &&
           end <= win_base && (end <= img_base || base >= img_base + img_size);
}

static void clean(struct el2_s2 *s, const void *p, u32 size)
{
    if (s->clean)
        s->clean(p, size);
}

void el2_s2_set_pool(struct el2_s2 *s, u64 (*tables)[EL2_S2_TABLE_ENTRIES], u32 count)
{
    s->extra = tables;
    s->extra_count = tables ? count : 0;
}

u32 el2_s2_pool_tables_for(u64 window_size)
{
    return (u32)(window_size >> L2_SHIFT) + 64;
}

static bool pool_left(const struct el2_s2 *s)
{
    return s->pool_used < EL2_S2_POOL_TABLES + s->extra_count;
}

/* The next free table: the static ones first, then the extra ones. */
static u64 *pool_take(struct el2_s2 *s)
{
    u32 i = s->pool_used++;

    return i < EL2_S2_POOL_TABLES ? s->pool[i] : s->extra[i - EL2_S2_POOL_TABLES];
}

/*
 * The table an entry points to. With create, a block becomes one: it is made invalid and flushed
 * first, because a block and a table over the same range must never both be in a TLB. Each of its
 * 512 entries maps one shift-sized piece of base with the block's attributes.
 */
static u64 *child(struct el2_s2 *s, u64 *entry, u64 base, u32 shift, bool create)
{
    u64 *t, attrs;

    if ((*entry & DESC_MASK) == DESC_TABLE)
        return (u64 *)(uintptr_t)(*entry & TABLE_ADDR);
    /* a zero entry is unmapped (el2_s2_unmap): splitting it would map its range again */
    if (!create || (*entry & DESC_MASK) != DESC_BLOCK || !pool_left(s))
        return NULL;

    attrs = *entry & ~(TABLE_ADDR | DESC_MASK);
    t = pool_take(s);
    /* break: the block is invalid, in memory and in every TLB, before the table is filled */
    *entry = 0;
    clean(s, entry, sizeof *entry);
    s->flush();
    /* make: the filled table reaches memory before the entry that points to it */
    for (u64 i = 0; i < EL2_S2_TABLE_ENTRIES; i++)
        t[i] = (base + (i << shift)) | attrs | (shift == L3_SHIFT ? DESC_PAGE : DESC_BLOCK);
    clean(s, t, EL2_S2_TABLE_ENTRIES * sizeof *t);
    *entry = (u64)(uintptr_t)t | DESC_TABLE;
    clean(s, entry, sizeof *entry);
    return t;
}

/* The level-2 entry of ipa, or NULL when its level-1 entry is not a table (unmapped, or beyond the 2 TiB). */
static u64 *l2_entry(struct el2_s2 *s, u64 ipa)
{
    u64 l1;

    if (ipa >> L1_SHIFT >= EL2_S2_L1_ENTRIES)
        return NULL;
    l1 = s->l1[ipa >> L1_SHIFT];
    if ((l1 & DESC_MASK) != DESC_TABLE)
        return NULL;
    return &((u64 *)(uintptr_t)(l1 & TABLE_ADDR))[(ipa >> L2_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)];
}

enum el2_s2_split el2_s2_split_at(struct el2_s2 *s, u64 ipa)
{
    u64 *entry = l2_entry(s, ipa);

    if (!entry)
        return EL2_S2_SPLIT_UNMAPPED;
    if ((*entry & DESC_MASK) == DESC_TABLE)
        return EL2_S2_SPLIT_ALREADY;
    if ((*entry & DESC_MASK) != DESC_BLOCK)
        return EL2_S2_SPLIT_UNMAPPED;
    if (!pool_left(s))
        return EL2_S2_SPLIT_POOL_EMPTY;
    child(s, entry, ipa >> L2_SHIFT << L2_SHIFT, L3_SHIFT, true);
    return EL2_S2_SPLIT_DONE;
}

/* The level-3 descriptor of the page of ipa (DRAM), or NULL where there is none and !create. */
static u64 *page_desc(struct el2_s2 *s, u64 ipa, bool create)
{
    u64 *l2 = child(s, &s->l1[ipa >> L1_SHIFT], ipa >> L1_SHIFT << L1_SHIFT, L2_SHIFT, create);
    u64 *l3;

    if (!l2)
        return NULL;
    l3 = child(s, &l2[(ipa >> L2_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)], ipa >> L2_SHIFT << L2_SHIFT, L3_SHIFT,
               create);
    return l3 ? &l3[(ipa >> L3_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)] : NULL;
}

u64 el2_s2_page_descriptor(struct el2_s2 *s, u64 ipa)
{
    u64 *page;

    if (!el2_s2_in_dram(ipa))
        return 0;
    page = page_desc(s, ipa, false);
    return page ? *page : 0;
}

bool el2_s2_set_xn(struct el2_s2 *s, u64 ipa, bool xn)
{
    u64 *page;

    if (!el2_s2_in_dram(ipa))
        return false;
    page = page_desc(s, ipa, xn);
    if (!page)
        return !xn; /* not split: no page was ever execute-never; with xn the pool is empty */
    *page = xn ? *page | S2_XN : *page & ~S2_XN;
    return true;
}

bool el2_s2_xn_vbar(struct el2_s2 *s, bool xn)
{
    if (!s->vbar || s->xn == xn || !el2_s2_set_xn(s, s->vbar, xn))
        return false;
    s->xn = xn;
    return true;
}

bool el2_s2_track_vbar(struct el2_s2 *s, u64 vbar)
{
    bool changed;

    if (vbar && vbar == s->vbar)
        return false;
    changed = el2_s2_xn_vbar(s, false);
    s->vbar = 0;
    if (el2_s2_set_xn(s, vbar, true)) {
        s->vbar = vbar;
        s->xn = true;
        changed = true;
    }
    return changed;
}

int el2_s2_unmap_page(struct el2_s2 *s, u64 ipa)
{
    u64 *page;

    if (ipa >= EL2_S2_DRAM_BASE)
        return -1;
    switch (el2_s2_split_at(s, ipa)) {
    case EL2_S2_SPLIT_POOL_EMPTY:
        return -1;
    case EL2_S2_SPLIT_UNMAPPED:
        return 0; /* the whole block is gone already */
    case EL2_S2_SPLIT_DONE:
    case EL2_S2_SPLIT_ALREADY:
        break;
    }
    page = page_desc(s, ipa, false);
    if (!page)
        return -1;
    if (!*page)
        return 0;
    *page = 0;
    clean(s, page, sizeof *page);
    return 1;
}

int el2_s2_unmap_range(struct el2_s2 *s, u64 base, u64 size)
{
    const u64 block = BIT(L2_SHIFT), page = BIT(L3_SHIFT);
    u64 end = base + size;
    int n = 0;

    if (!size || (base | size) & (page - 1) || !el2_s2_in_dram(base) || size > EL2_S2_DRAM_END - base)
        return -1;
    for (u64 ipa = base, next; ipa < end; ipa = next) {
        u64 *entry = l2_entry(s, ipa);
        u64 kind;
        u64 *l3;

        next = (ipa | (block - 1)) + 1;
        if (next > end)
            next = end;
        if (!entry)
            return -1;
        kind = *entry & DESC_MASK;
        if (kind != DESC_BLOCK && kind != DESC_TABLE)
            continue; /* unmapped before */
        if (kind == DESC_BLOCK && next - ipa == block) {
            *entry = 0;
            clean(s, entry, sizeof *entry);
            n += EL2_S2_TABLE_ENTRIES;
            continue;
        }
        l3 = child(s, entry, ipa & ~(block - 1), L3_SHIFT, true);
        if (!l3)
            return -1;
        for (u64 p = ipa; p < next; p += page) {
            u64 *d = &l3[(p >> L3_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)];

            if (!*d)
                continue;
            *d = 0;
            clean(s, d, sizeof *d);
            n++;
        }
    }
    return n;
}

enum el2_s2_abort el2_s2_classify(u64 esr, u64 hpfar, u64 far, u64 xn_vbar)
{
    /* T6050 leaves HPFAR_EL2 zero on a permission fault; this guest's FAR is already its identity IPA. */
    u64 ipa = hpfar ? el2_s2_hpfar_ipa(hpfar) | (far & (BIT(L3_SHIFT) - 1)) : far;

    if (!xn_vbar || FIELD_GET(ESR_EC, esr) != ESR_EC_IABORT_LOWER ||
        (esr & IFSC_PERMISSION_MASK) != IFSC_PERMISSION)
        return EL2_S2_OTHER;
    if (ipa >= xn_vbar && ipa < xn_vbar + EL2_VECTOR_TABLE_SIZE) {
        /* Past an entry's first word the guest already ran part of it, so its registers are no longer its own. */
        if ((ipa - xn_vbar) & VECTOR_ENTRY_MASK)
            return EL2_S2_PAGE;
        return (ipa - xn_vbar) & VECTOR_KIND ? EL2_S2_VECTOR : EL2_S2_SYNC_VECTOR;
    }
    return ipa >> L3_SHIFT == xn_vbar >> L3_SHIFT ? EL2_S2_PAGE : EL2_S2_OTHER;
}

#define FSC_MASK        0x3f
#define FSC_KIND_MASK   0x3c
#define FSC_LEVEL_MASK  0x03
#define FSC_ADDRSIZE    0x00
#define FSC_TRANSLATION 0x04

enum el2_s2_fault el2_s2_fault_kind(u64 esr)
{
    u32 ec = FIELD_GET(ESR_EC, esr);

    if (ec != ESR_EC_IABORT_LOWER && ec != ESR_EC_DABORT_LOWER)
        return EL2_S2F_OTHER;
    switch (esr & FSC_MASK & FSC_KIND_MASK) {
    case FSC_ADDRSIZE:
        return EL2_S2F_ADDRSIZE;
    case FSC_TRANSLATION:
        return EL2_S2F_TRANSLATION;
    default:
        return EL2_S2F_OTHER;
    }
}

bool el2_s2_retry_ok(struct el2_s2_retry *r, u64 ipa)
{
    if (r->ipa != ipa) {
        r->ipa = ipa;
        r->count = 0;
    }
    if (r->count >= EL2_S2_RETRY_MAX)
        return false;
    r->count++;
    return true;
}

void el2_s2_retry_reset(struct el2_s2_retry *r)
{
    *r = (struct el2_s2_retry){0};
}

/* The descriptor that translates ipa is valid: a 2 MiB block, or a page of a split block. */
static bool ipa_mapped(struct el2_s2 *s, u64 ipa)
{
    u64 *entry = l2_entry(s, ipa);

    if (!entry)
        return false;
    if ((*entry & DESC_MASK) == DESC_BLOCK)
        return true;
    if ((*entry & DESC_MASK) != DESC_TABLE)
        return false;
    return ((u64 *)(uintptr_t)(*entry & TABLE_ADDR))[(ipa >> L3_SHIFT) & (EL2_S2_TABLE_ENTRIES - 1)] & 1;
}

bool el2_s2_ipa_mapped(struct el2_s2 *s, u64 ipa)
{
    return ipa_mapped(s, ipa);
}

enum el2_s2_reaction el2_s2_react(struct el2_s2 *s, struct el2_s2_retry *r, u64 esr, u64 ipa)
{
    u64 *entry;

    switch (el2_s2_fault_kind(esr)) {
    case EL2_S2F_ADDRSIZE:
        switch (esr & FSC_LEVEL_MASK) {
        case 0:
        case 1:
            return l2_entry(s, ipa) ? EL2_S2R_ABOVE_BLOCK : EL2_S2R_NOT_MINE;
        case 3:
            entry = l2_entry(s, ipa);
            return entry && (*entry & DESC_MASK) == DESC_TABLE ? EL2_S2R_ON_PAGE : EL2_S2R_NOT_MINE;
        }
        switch (el2_s2_split_at(s, ipa)) {
        case EL2_S2_SPLIT_DONE:
            return EL2_S2R_SPLIT;
        case EL2_S2_SPLIT_ALREADY:
            /* another vCPU split the block between this fault and now */
            return el2_s2_retry_ok(r, ipa) ? EL2_S2R_RETRY : EL2_S2R_RETRY_LOOP;
        case EL2_S2_SPLIT_POOL_EMPTY:
            return EL2_S2R_POOL_EMPTY;
        case EL2_S2_SPLIT_UNMAPPED:
            break;
        }
        return EL2_S2R_NOT_MINE;
    case EL2_S2F_TRANSLATION:
        if (!ipa_mapped(s, ipa))
            return EL2_S2R_NOT_MINE;
        return el2_s2_retry_ok(r, ipa) ? EL2_S2R_RETRY : EL2_S2R_RETRY_LOOP;
    case EL2_S2F_OTHER:
        break;
    }
    return EL2_S2R_NOT_MINE;
}

enum el2_s2_abort el2_s2_classify_at(struct el2_s2 *s, u64 esr, u64 hpfar, u64 far, u64 xn_vbar)
{
    u64 ipa = hpfar ? el2_s2_hpfar_ipa(hpfar) : far;

    if (FIELD_GET(ESR_EC, esr) == ESR_EC_DABORT_LOWER && el2_s2_fault_kind(esr) == EL2_S2F_TRANSLATION &&
        ipa < EL2_S2_DRAM_BASE && !ipa_mapped(s, ipa))
        return EL2_S2_ABORT_HOLE;
    return el2_s2_classify(esr, hpfar, far, xn_vbar);
}
