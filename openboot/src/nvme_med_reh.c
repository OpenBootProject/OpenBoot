/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nvme_med_reh.h"
#include "string.h"
#include "dbg/dbg_util.h"

#define BLK 4096u

u64 med_reh_mem_bytes(u32 cap_pages)
{
    return (u64)cap_pages * BLK + (u64)cap_pages * 2 * sizeof(struct med_reh_entry);
}

int med_reh_init(struct med_reh *r, void *mem, u64 mem_bytes, u32 cap_pages)
{
    if (cap_pages == 0 || cap_pages > 0x7FFFFFFFu || mem_bytes < med_reh_mem_bytes(cap_pages))
        return -1;
    memset(r, 0, sizeof(*r));
    r->pages = mem;
    r->idx = (struct med_reh_entry *)(r->pages + (u64)cap_pages * BLK);
    r->slots = cap_pages * 2;
    r->st.cap_pages = cap_pages;
    memset(r->idx, 0, (u64)r->slots * sizeof(*r->idx));
    return 0;
}

/* the entry of lba, or the empty slot where it belongs; the index never fills up (med_reh_write keeps one slot free), so the probe ends */
static struct med_reh_entry *find(const struct med_reh *r, u64 lba)
{
    u32 i = (u32)(lba % r->slots);
    while (r->idx[i].key && r->idx[i].key != lba + 1)
        i = (i + 1) % r->slots;
    return &r->idx[i];
}

static bool is_zero(const u8 *blk)
{
    for (u32 i = 0; i < BLK; i++) {
        if (blk[i])
            return false;
    }
    return true;
}

int med_reh_write(struct med_reh *r, u64 lba, u32 n, const u8 *data)
{
    u32 new_pages = 0, new_keys = 0;
    /* key 0 means empty, and a wrapped LBA would alias the start of the disk */
    if (lba + n < lba)
        return -1;
    for (u32 b = 0; b < n; b++) {
        const struct med_reh_entry *e = find(r, lba + b);
        if (!e->key)
            new_keys++;
        if (!is_zero(data + (u64)b * BLK) && (!e->key || e->page == REH_ZERO))
            new_pages++;
    }
    if (new_pages > r->st.cap_pages - r->st.used_pages || new_keys >= r->slots - r->used_slots) {
        r->st.full_refusals++;
        return -1;
    }
    for (u32 b = 0; b < n; b++) {
        const u8 *src = data + (u64)b * BLK;
        struct med_reh_entry *e = find(r, lba + b);
        if (!e->key) {
            e->key = lba + b + 1;
            e->page = REH_ZERO;
            r->used_slots++;
        }
        if (is_zero(src)) {
            r->st.zero_blocks++;
            if (e->page != REH_ZERO)
                memset(r->pages + (u64)e->page * BLK, 0, BLK);
        } else {
            if (e->page == REH_ZERO)
                e->page = r->st.used_pages++;
            memcpy(r->pages + (u64)e->page * BLK, src, BLK);
        }
    }
    r->st.writes++;
    r->st.blocks += n;
    return 0;
}

bool med_reh_read_blk(void *ctx, u64 lba, u8 *out4k)
{
    const struct med_reh *r = ctx;
    const struct med_reh_entry *e = find(r, lba);
    if (!e->key)
        return false;
    if (e->page == REH_ZERO)
        memset(out4k, 0, BLK);
    else
        memcpy(out4k, r->pages + (u64)e->page * BLK, BLK);
    return true;
}

void med_reh_flush(struct med_reh *r)
{
    r->st.flushes++;
}

const struct med_reh_stats *med_reh_stats(const struct med_reh *r)
{
    return &r->st;
}

int med_reh_full_line(char *out, u32 cap, u64 lba, u32 n)
{
    int len = dbg_snprintf(out, cap, "nvme-reh: full lba=0x%llx n=%u", (unsigned long long)lba, n);
    return len >= 0 && (u32)len < cap ? len : -1;
}

int med_reh_flush_line(char *out, u32 cap, u32 seq)
{
    int len = dbg_snprintf(out, cap, "nvme-reh: flush seq=%u", seq);
    return len >= 0 && (u32)len < cap ? len : -1;
}

int med_reh_blk_tag(char *out, u32 cap, u32 seq)
{
    int len = dbg_snprintf(out, cap, "nvme-reh: blk %u", seq);
    return len >= 0 && (u32)len < cap ? len : -1;
}
