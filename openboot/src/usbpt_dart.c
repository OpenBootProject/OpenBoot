/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Identity DART table builder (usbpt_dart.h). Pure: only memset. */

#include "usbpt_dart.h"
#include "string.h"

#define PAGE USBPT_DART_PAGE
#define ENTRIES USBPT_DART_ENTRIES
#define L0_SHIFT USBPT_DART_L0_SHIFT
#define L1_SHIFT USBPT_DART_L1_SHIFT
#define L2_SHIFT USBPT_DART_L2_SHIFT
#define PA_MASK 0x3ffffffc00ULL

static u64 down(u64 x) { return x & ~(PAGE - 1); }
static u64 up(u64 x) { return (x + PAGE - 1) & ~(PAGE - 1); }

/* Rounds every range outward, clips to [lo, hi), sorts and merges touching ones. Returns the count. */
static u32 normalize(u64 lo, u64 hi, const struct usbpt_range *r, u32 n, struct usbpt_range out[USBPT_DART_MAX_HOLES])
{
    u32 m = 0;
    for (u32 i = 0; i < n; i++) {
        u64 a = down(r[i].base), b = up(r[i].base + r[i].size);
        if (!r[i].size || b <= lo || a >= hi)
            continue;
        if (a < lo)
            a = lo;
        if (b > hi)
            b = hi;
        u32 j = m++;
        for (; j && out[j - 1].base > a; j--)
            out[j] = out[j - 1];
        out[j].base = a;
        out[j].size = b - a;
    }
    u32 k = 0;
    for (u32 i = 0; i < m; i++) {
        if (k && out[k - 1].base + out[k - 1].size >= out[i].base) {
            u64 end = out[i].base + out[i].size;
            if (end > out[k - 1].base + out[k - 1].size)
                out[k - 1].size = end - out[k - 1].base;
        } else {
            out[k++] = out[i];
        }
    }
    return k;
}

static u32 chunks(u64 base, u64 size) { return (u32)(((base + size - 1) >> L1_SHIFT) - (base >> L1_SHIFT) + 1); }
static u32 slices(u64 base, u64 size) { return (u32)(((base + size - 1) >> L0_SHIFT) - (base >> L0_SHIFT) + 1); }
static u64 idx(u64 iova, int shift) { return (iova >> shift) & (ENTRIES - 1); }

int usbpt_dart_plan(u64 win_base, u64 win_size, const struct usbpt_range *holes, u32 nholes, struct usbpt_dart_plan *out)
{
    struct usbpt_range h[USBPT_DART_MAX_HOLES];

    if ((win_base | win_size) & (PAGE - 1) || !win_size)
        return USBPT_DART_E_ALIGN;
    if (win_size > USBPT_DART_MAX_WINDOW || win_base >= 1ULL << USBPT_DART_VA_BITS || win_size > (1ULL << USBPT_DART_VA_BITS) - win_base)
        return USBPT_DART_E_WINDOW;
    if (nholes > USBPT_DART_MAX_HOLES)
        return USBPT_DART_E_HOLES;
    u32 m = normalize(win_base, win_base + win_size, holes, nholes, h);
    u64 hole_pages = 0;
    for (u32 i = 0; i < m; i++)
        hole_pages += h[i].size / PAGE;
    u64 pages = win_size / PAGE;
    if (hole_pages == pages)
        return USBPT_DART_E_NO_PAGES;
    out->base = win_base;
    out->size = win_size;
    out->l1_count = slices(win_base, win_size);
    out->l2_count = chunks(win_base, win_size);
    out->bytes = (1 + (u64)out->l1_count + out->l2_count) * PAGE;
    out->mapped_pages = (u32)(pages - hole_pages);
    out->hole_pages = (u32)hole_pages;
    return 0;
}

int usbpt_dart_build(const struct usbpt_dart_plan *p, const struct usbpt_range *holes, u32 nholes, void *buf, u64 buf_size, u64 buf_pa)
{
    struct usbpt_range h[USBPT_DART_MAX_HOLES];
    u8 *b = buf;

    if (nholes > USBPT_DART_MAX_HOLES)
        return USBPT_DART_E_HOLES;
    if (buf_size < p->bytes || buf_pa & (PAGE - 1))
        return USBPT_DART_E_BUF;
    memset(b, 0, p->bytes);
    u32 m = normalize(p->base, p->base + p->size, holes, nholes, h);

    u64 *l0 = (u64 *)b;
    u8 *l1_pages = b + PAGE, *l2_pages = b + (1 + (u64)p->l1_count) * PAGE;
    u64 l1_pa = buf_pa + PAGE, l2_pa = buf_pa + (1 + (u64)p->l1_count) * PAGE;
    u64 slice0 = p->base >> L0_SHIFT, chunk0 = p->base >> L1_SHIFT;
    for (u32 j = 0; j < p->l1_count; j++)
        l0[idx((slice0 + j) << L0_SHIFT, L0_SHIFT)] = usbpt_dart_tbl(l1_pa + (u64)j * PAGE);
    for (u32 k = 0; k < p->l2_count; k++) {
        u64 a = (chunk0 + k) << L1_SHIFT;
        ((u64 *)(l1_pages + ((a >> L0_SHIFT) - slice0) * PAGE))[idx(a, L1_SHIFT)] = usbpt_dart_tbl(l2_pa + (u64)k * PAGE);
    }

    u32 cur = 0;
    for (u64 a = p->base; a < p->base + p->size; a += PAGE) {
        while (cur < m && h[cur].base + h[cur].size <= a)
            cur++;
        if (cur < m && h[cur].base <= a)
            continue;
        u64 k = (a >> L1_SHIFT) - chunk0;
        ((u64 *)(l2_pages + k * PAGE))[idx(a, L2_SHIFT)] = usbpt_dart_pte(a);
    }
    return 0;
}

bool usbpt_dart_walk(const void *buf, u64 buf_size, u64 buf_pa, u64 iova, u64 *pa)
{
    static const int shift[3] = {L0_SHIFT, L1_SHIFT, L2_SHIFT};
    u64 tbl = buf_pa;

    if (iova >> USBPT_DART_VA_BITS)
        return false;
    for (int lvl = 0; lvl < 3; lvl++) {
        if (tbl < buf_pa + (lvl ? PAGE : 0) || (tbl - buf_pa) & (PAGE - 1) || tbl - buf_pa > buf_size || buf_size - (tbl - buf_pa) < PAGE)
            return false;
        u64 e = ((const u64 *)((const u8 *)buf + (tbl - buf_pa)))[idx(iova, shift[lvl])];
        if (!(e & 1))
            return false;
        tbl = (e & PA_MASK) << 4;
    }
    /* the last entry is a leaf: tbl now holds its output address */
    *pa = tbl | (iova & (PAGE - 1));
    return true;
}

u32 usbpt_dart_mapped_in(const void *buf, u64 buf_size, u64 buf_pa, const struct usbpt_range *r, u32 n)
{
    u32 mapped = 0;
    for (u32 i = 0; i < n; i++) {
        if (!r[i].size)
            continue;
        for (u64 a = down(r[i].base); a < up(r[i].base + r[i].size); a += PAGE) {
            u64 pa;
            if (usbpt_dart_walk(buf, buf_size, buf_pa, a, &pa) && pa == a)
                mapped++;
        }
    }
    return mapped;
}

int usbpt_dart_holes_cover(const struct usbpt_range *s2_holes, u32 n_s2, const struct usbpt_range *dart_holes, u32 n_d)
{
    struct usbpt_range d[USBPT_DART_MAX_HOLES];

    if (n_d > USBPT_DART_MAX_HOLES)
        return USBPT_DART_E_HOLES;
    u32 m = normalize(0, ~0ULL - PAGE + 1, dart_holes, n_d, d);
    for (u32 i = 0; i < n_s2; i++) {
        if (!s2_holes[i].size)
            continue;
        u64 a = down(s2_holes[i].base), b = up(s2_holes[i].base + s2_holes[i].size);
        bool in = false;
        for (u32 j = 0; j < m; j++)
            in |= d[j].base <= a && b <= d[j].base + d[j].size;
        if (!in)
            return 1 + (int)i;
    }
    return 0;
}

bool usbpt_dart_sid_free(usbpt_dart_rd_fn rd, void *ctx, u32 sid)
{
    return sid < 16 && !(rd(ctx, USBPT_DART_OFF_TTBR_BASE + 4 * sid) & 1) &&
           !(rd(ctx, USBPT_DART_OFF_ENSTREAM_BASE + 4 * (sid / 32)) & (1u << (sid % 32)));
}

int usbpt_dart_sid_install(usbpt_dart_rd_fn rd, usbpt_dart_wr_fn wr, void *ctx, u32 sid, u64 table_pa)
{
    u32 en = USBPT_DART_OFF_ENSTREAM_BASE + 4 * (sid / 32);

    if (sid >= 16)
        return USBPT_DART_E_ALIGN; /* usb DARTs have sid-count 16; higher stream registers are never touched */
    if (!usbpt_dart_sid_free(rd, ctx, sid))
        return USBPT_DART_E_BUSY;
    wr(ctx, USBPT_DART_OFF_TTBR_BASE + 4 * sid, usbpt_dart_ttbr(table_pa));
    wr(ctx, USBPT_DART_OFF_TCR_BASE + 4 * sid, USBPT_DART_TCR);
    wr(ctx, en, 1u << (sid % 32));
    wr(ctx, USBPT_DART_OFF_TLBCMD, USBPT_DART_TLB_FLUSH_SID(sid));
    return 0;
}

bool usbpt_dart_sid_ok(usbpt_dart_rd_fn rd, void *ctx, u32 sid, u64 table_pa)
{
    return (rd(ctx, USBPT_DART_OFF_TCR_BASE + 4 * sid) & USBPT_DART_TCR) == USBPT_DART_TCR &&
           rd(ctx, USBPT_DART_OFF_TTBR_BASE + 4 * sid) == usbpt_dart_ttbr(table_pa);
}
