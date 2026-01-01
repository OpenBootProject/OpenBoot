/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See wlan_dart.h. */
#include "wlan_dart.h"
#include "string.h"

#define PAGE USBPT_DART_PAGE
#define IDX(v, s) (((v) >> (s)) & (USBPT_DART_ENTRIES - 1))
#define PA_MASK 0x3ffffffc00ULL

static int check(const struct wlan_dart_range *r, u32 n)
{
    for (u32 i = 0; i < n; i++) {
        if (((r[i].iova | r[i].pa | r[i].size) & (PAGE - 1)) || !r[i].size || r[i].iova >= 1ULL << USBPT_DART_VA_BITS ||
            r[i].size > (1ULL << USBPT_DART_VA_BITS) - r[i].iova)
            return WLAN_DART_E_ALIGN;
        if (i && r[i].iova < r[i - 1].iova + r[i - 1].size)
            return WLAN_DART_E_ORDER;
    }
    return 0;
}

/* Walks the ranges in order and calls back once per new L1 (slice) and new L2 (chunk); sorted ranges touch each one in a single run. */
static u64 pages(const struct wlan_dart_range *r, u32 n)
{
    u64 np = 1, last_slice = ~0ULL, last_chunk = ~0ULL;

    for (u32 i = 0; i < n; i++)
        for (u64 c = r[i].iova >> USBPT_DART_L1_SHIFT; c <= (r[i].iova + r[i].size - 1) >> USBPT_DART_L1_SHIFT; c++) {
            u64 s = c >> (USBPT_DART_L0_SHIFT - USBPT_DART_L1_SHIFT);

            if (s != last_slice)
                np++, last_slice = s;
            if (c != last_chunk)
                np++, last_chunk = c;
        }
    return np;
}

u64 wlan_dart_bytes(const struct wlan_dart_range *r, u32 n, int *err)
{
    int rc = check(r, n);

    if (err)
        *err = rc;
    return rc ? 0 : pages(r, n) * PAGE;
}

int wlan_dart_build(const struct wlan_dart_range *r, u32 n, void *buf, u64 buf_size, u64 buf_pa)
{
    u8 *b = buf;
    u64 *l0 = buf, *l1 = NULL, *l2 = NULL, next = 1, last_slice = ~0ULL, last_chunk = ~0ULL, bytes;
    int rc = check(r, n);

    if (rc)
        return rc;
    bytes = pages(r, n) * PAGE;
    if (buf_size < bytes || (buf_pa & (PAGE - 1)) || ((uintptr_t)buf & (PAGE - 1)))
        return WLAN_DART_E_BUF;
    memset(b, 0, bytes);
    for (u32 i = 0; i < n; i++)
        for (u64 a = r[i].iova; a < r[i].iova + r[i].size; a += PAGE) {
            u64 c = a >> USBPT_DART_L1_SHIFT, s = a >> USBPT_DART_L0_SHIFT;

            if (s != last_slice) {
                l1 = (u64 *)(b + next * PAGE);
                l0[IDX(a, USBPT_DART_L0_SHIFT)] = usbpt_dart_tbl(buf_pa + next * PAGE);
                next++;
                last_slice = s;
            }
            if (c != last_chunk) {
                l2 = (u64 *)(b + next * PAGE);
                l1[IDX(a, USBPT_DART_L1_SHIFT)] = usbpt_dart_tbl(buf_pa + next * PAGE);
                next++;
                last_chunk = c;
            }
            if (!r[i].reserve)
                l2[IDX(a, USBPT_DART_L2_SHIFT)] = usbpt_dart_pte(r[i].pa + (a - r[i].iova));
        }
    return 0;
}

/* the table page that holds iova's entry at level 0 (the L0 itself), 1 (the L1) or 2 (the L2 page that covers 32 MiB around iova), NULL when a
 * level above is missing or points outside the buffer */
void *wlan_dart_page(void *buf, u64 buf_size, u64 buf_pa, u64 iova, int level)
{
    static const int shift[2] = {USBPT_DART_L0_SHIFT, USBPT_DART_L1_SHIFT};
    u64 tbl = buf_pa;

    if (level < 0 || level > 2 || buf_size < PAGE || iova >= 1ULL << USBPT_DART_VA_BITS)
        return NULL;
    for (int lvl = 0; lvl < level; lvl++) {
        u64 e = ((u64 *)((u8 *)buf + (tbl - buf_pa)))[IDX(iova, shift[lvl])];

        if (!(e & 1))
            return NULL;
        tbl = (e & PA_MASK) << 4;
        if (tbl < buf_pa || tbl - buf_pa > buf_size - PAGE || ((tbl - buf_pa) & (PAGE - 1)))
            return NULL;
    }
    return (u8 *)buf + (tbl - buf_pa);
}

/* the L2 entry of iova inside the table, NULL when a level is missing or points outside the buffer */
static u64 *leaf(void *buf, u64 buf_size, u64 buf_pa, u64 iova)
{
    u64 *l2 = wlan_dart_page(buf, buf_size, buf_pa, iova, 2);

    return l2 ? l2 + IDX(iova, USBPT_DART_L2_SHIFT) : NULL;
}

int wlan_dart_leaves(void *buf, u64 buf_size, u64 buf_pa, u64 iova, u64 pa, u64 size)
{
    bool clear = pa == ~0ULL;
    int n = 0;

    if (((iova | size | (clear ? 0 : pa)) & (PAGE - 1)) || !size || buf_size < PAGE || iova >= 1ULL << USBPT_DART_VA_BITS ||
        size > (1ULL << USBPT_DART_VA_BITS) - iova)
        return WLAN_DART_E_ALIGN;
    for (u64 a = iova; a < iova + size; a += PAGE)
        if (!leaf(buf, buf_size, buf_pa, a))
            return WLAN_DART_E_WALK;
    for (u64 a = iova; a < iova + size; a += PAGE, n++)
        *leaf(buf, buf_size, buf_pa, a) = clear ? 0 : usbpt_dart_pte(pa + (a - iova));
    return n;
}

/* ---- the catch-all (WLAN_S3_TRAP=1) ---- */

struct trap_ctx {
    u8 *b;
    u64 pa, size, next; /* the buffer, its address as the DART sees it, its size, the next free page index */
    u64 l2_pa, l1_pa;   /* the shared scratch L2 and L1 pages, 0 until the first entry needs them */
};

/* the table page an entry points at, NULL when it is outside the buffer or not page aligned */
static u64 *sub(const struct trap_ctx *c, u64 e)
{
    u64 tbl = (e & PA_MASK) << 4;

    if (tbl < c->pa || tbl - c->pa > c->size - PAGE || ((tbl - c->pa) & (PAGE - 1)))
        return NULL;
    return (u64 *)(c->b + (tbl - c->pa));
}

/* a zeroed page, filled with `e` in every entry when e != 0; NULL when the buffer is full */
static u64 *take(struct trap_ctx *c, u64 e, u64 *pa)
{
    u64 *p;

    if ((c->next + 1) * PAGE > c->size)
        return NULL;
    p = (u64 *)(c->b + c->next * PAGE);
    *pa = c->pa + c->next * PAGE;
    c->next++;
    for (u32 i = 0; i < USBPT_DART_ENTRIES; i++)
        p[i] = e;
    return p;
}

static bool shared_l2(struct trap_ctx *c, u64 far_pa)
{
    u64 pa;

    if (!c->l2_pa) {
        if (!take(c, usbpt_dart_pte(far_pa), &pa))
            return false;
        c->l2_pa = pa;
    }
    return true;
}

static bool shared_l1(struct trap_ctx *c, u64 far_pa)
{
    u64 pa;

    if (!c->l1_pa) {
        if (!shared_l2(c, far_pa) || !take(c, usbpt_dart_tbl(c->l2_pa), &pa))
            return false;
        c->l1_pa = pa;
    }
    return true;
}

int wlan_dart_trap(void *buf, u64 buf_size, u64 buf_pa, u64 *used, const struct wlan_dart_trap *t)
{
    struct trap_ctx c = {.b = buf, .pa = buf_pa, .size = buf_size};
    u64 *l0 = buf, pa;
    u32 slices = t->whole ? 1u << (WLAN_DART_TRAP_VA_BITS - USBPT_DART_L0_SHIFT) : 1u;

    if ((t->low_pa | t->far_pa) & (PAGE - 1))
        return WLAN_DART_E_ALIGN;
    if (buf_size < PAGE || (buf_pa & (PAGE - 1)) || ((uintptr_t)buf & (PAGE - 1)) || *used < PAGE || (*used & (PAGE - 1)) || *used > buf_size)
        return WLAN_DART_E_BUF;
    c.next = *used / PAGE;
    for (u32 s = 0; s < slices; s++) {
        u64 e0 = l0[s], *l1;

        if (e0 & 1) {
            l1 = sub(&c, e0);
            if (!l1)
                return WLAN_DART_E_WALK;
        } else if (s) { /* a slice above the first the plan does not touch: the shared scratch L1 */
            if (!shared_l1(&c, t->far_pa))
                return WLAN_DART_E_BUF;
            l0[s] = usbpt_dart_tbl(c.l1_pa);
            continue;
        } else { /* the first slice has the low gigabyte whatever the plan is */
            l1 = take(&c, 0, &pa);
            if (!l1)
                return WLAN_DART_E_BUF;
            l0[0] = usbpt_dart_tbl(pa);
        }
        for (u32 k = 0; k < USBPT_DART_ENTRIES; k++) {
            u64 base = ((u64)s << USBPT_DART_L0_SHIFT) | ((u64)k << USBPT_DART_L1_SHIFT), *l2;
            bool low = base < WLAN_DART_TRAP_LOW;

            if (!low && !t->whole)
                break;
            if (l1[k] & 1) {
                l2 = sub(&c, l1[k]);
                if (!l2)
                    return WLAN_DART_E_WALK;
                for (u32 j = 0; j < USBPT_DART_ENTRIES; j++)
                    if (!(l2[j] & 1))
                        l2[j] = usbpt_dart_pte(low ? t->low_pa : t->far_pa);
            } else if (low) {
                if (!take(&c, usbpt_dart_pte(t->low_pa), &pa))
                    return WLAN_DART_E_BUF;
                l1[k] = usbpt_dart_tbl(pa);
            } else {
                if (!shared_l2(&c, t->far_pa))
                    return WLAN_DART_E_BUF;
                l1[k] = usbpt_dart_tbl(c.l2_pa);
            }
        }
    }
    *used = c.next * PAGE;
    return 0;
}

/* ---- the zero alias (WLAN_S3_ZALIAS=1) ---- */

int wlan_dart_alias(void *buf, u64 buf_size, u64 buf_pa, u64 *used, u64 iova, u64 size, u64 pa)
{
    struct trap_ctx c = {.b = buf, .pa = buf_pa, .size = buf_size, .next = *used / PAGE};
    u64 *l0 = buf, *l1, *l2, tpa;
    const u64 chunk = 1ULL << USBPT_DART_L1_SHIFT;

    if ((iova | size) & (chunk - 1) || !size || ((iova + size - 1) >> USBPT_DART_L0_SHIFT) || (pa & (PAGE - 1)))
        return WLAN_DART_E_ALIGN;
    if (buf_size < PAGE || (buf_pa & (PAGE - 1)) || ((uintptr_t)buf & (PAGE - 1)) || *used < PAGE || (*used & (PAGE - 1)) || *used > buf_size)
        return WLAN_DART_E_BUF;
    if (!(l0[0] & 1) || !(l1 = sub(&c, l0[0])))
        return WLAN_DART_E_WALK;
    for (u64 a = iova; a < iova + size; a += chunk) {
        u32 k = (u32)(a >> USBPT_DART_L1_SHIFT) & (USBPT_DART_ENTRIES - 1);

        if (!(l1[k] & 1)) {
            if (!take(&c, usbpt_dart_pte(pa), &tpa))
                return WLAN_DART_E_BUF;
            l1[k] = usbpt_dart_tbl(tpa);
            continue;
        }
        if (!(l2 = sub(&c, l1[k])))
            return WLAN_DART_E_WALK;
        for (u32 j = 0; j < USBPT_DART_ENTRIES; j++)
            if (!(l2[j] & 1))
                l2[j] = usbpt_dart_pte(pa);
    }
    *used = c.next * PAGE;
    return 0;
}
