/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* apcie_tunables: see apcie_tunables.h for the rule and its labels (PROVEN: EPCIE 0x19ac4 / 0x38b20; the pre-check is OpenBoot's). */
#include "apcie_tunables.h"

#define TUN_REC 24u

static u32 le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

struct rec {
    u32 off, size, mask, val; /* mask and val are the low halves, valid after the checks */
    u32 mask_hi, val_hi;
};

static void get_rec(const u8 *blob, u32 i, struct rec *r)
{
    const u8 *p = blob + (size_t)i * TUN_REC;
    r->off = le32(p);
    r->size = le32(p + 4);
    r->mask = le32(p + 8);
    r->mask_hi = le32(p + 12);
    r->val = le32(p + 16);
    r->val_hi = le32(p + 20);
}

static void clear(struct apcie_tun_result *r)
{
    if (!r)
        return;
    r->records = r->elided = r->matched = r->written = 0;
    r->first_bad = r->first_mm = -1;
    r->mm_off = r->mm_cur = r->mm_mask = r->mm_want = 0;
}

enum mode { M_CHECK, M_APPLY, M_DIFF };

static int walk(const void *blob, u32 len, u32 window_len, const struct apcie_tun_ops *ops, struct apcie_tun_result *res, enum mode mode)
{
    struct apcie_tun_result local;
    struct apcie_tun_result *r = res ? res : &local;
    clear(r);
    if (!blob && len)
        return APCIE_TUN_E_NULL;
    if (len % TUN_REC)
        return APCIE_TUN_E_LEN;
    if (mode != M_CHECK && (!ops || !ops->rd32 || (mode == M_APPLY && !ops->wr32)))
        return APCIE_TUN_E_NULL;
    u32 n = len / TUN_REC, elided = 0;
    const u8 *b = (const u8 *)blob;
    struct rec rec;

    /* pass 1: validate everything, touch nothing */
    for (u32 i = 0; i < n; i++) {
        get_rec(b, i, &rec);
        int bad = 0;
        if (rec.size == 0) {
            elided++;
            continue;
        }
        if (rec.size != 4)
            bad = APCIE_TUN_E_SIZE;
        else if (rec.off % 4)
            bad = APCIE_TUN_E_ALIGN;
        else if ((u64)rec.off + 4u > (u64)window_len)
            bad = APCIE_TUN_E_RANGE;
        else if (rec.mask_hi || rec.val_hi)
            bad = APCIE_TUN_E_HIGH;
        if (bad) {
            r->first_bad = (int)i;
            return bad;
        }
    }
    r->records = n;
    r->elided = elided;
    if (mode == M_CHECK)
        return APCIE_TUN_OK;

    /* pass 2: every record is good; apply in blob order */
    bool report = mode == M_DIFF && ops->mm != NULL;
    for (u32 i = 0; i < n; i++) {
        get_rec(b, i, &rec);
        if (rec.size == 0)
            continue;
        u32 old = ops->rd32(ops->ctx, rec.off);
        if ((old & rec.mask) == (rec.val & rec.mask)) {
            r->matched++;
            continue;
        }
        if (mode == M_DIFF && r->first_mm < 0) {
            r->first_mm = (int)i;
            r->mm_off = rec.off;
            r->mm_cur = old;
            r->mm_mask = rec.mask;
            r->mm_want = (old & ~rec.mask) | (rec.val & rec.mask);
        }
        /* WU5-S2-DIFFALL: one report per would-write record, from this same read; the callback's
         * false return silences the rest of the walk without touching any count */
        if (report && !ops->mm(ops->ctx, i, rec.off, old, rec.mask,
                               (old & ~rec.mask) | (rec.val & rec.mask)))
            report = false;
        if (mode == M_APPLY)
            ops->wr32(ops->ctx, rec.off, (old & ~rec.mask) | (rec.val & rec.mask));
        r->written++;
    }
    return APCIE_TUN_OK;
}

int apcie_tun_check(const void *blob, u32 len, u32 window_len, struct apcie_tun_result *r)
{
    return walk(blob, len, window_len, 0, r, M_CHECK);
}

int apcie_tun_apply(const void *blob, u32 len, u32 window_len, const struct apcie_tun_ops *ops, struct apcie_tun_result *r)
{
    return walk(blob, len, window_len, ops, r, M_APPLY);
}

int apcie_tun_diff(const void *blob, u32 len, u32 window_len, const struct apcie_tun_ops *ops, struct apcie_tun_result *r)
{
    return walk(blob, len, window_len, ops, r, M_DIFF);
}
