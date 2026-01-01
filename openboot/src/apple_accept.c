/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* apple_accept.h */

#include "string.h"
#include "apple_accept.h"
#include "nvme_gpt_types.h"

static u64 ld64(const u8 *p)
{
    u64 v = 0;
    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

static void st64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

static bool live_apple(const struct obslot_view *s, const struct gpt_entry *e)
{
    static const u8 zero[16];

    if (!gpt_entry_used(e))
        return false;
    if (memcmp(s->log_guid, zero, 16) && !memcmp(e->uniq, s->log_guid, 16))
        return false;
    return e->last < s->area_first || e->first > s->area_last;
}

static int put(struct apple_diff_line *out, int max, int n, u32 idx, u8 kind, u8 field, u8 len, const u8 *o, const u8 *w)
{
    if (n < max) {
        struct apple_diff_line *l = &out[n];
        memset(l, 0, sizeof(*l));
        l->slot_index = idx;
        l->kind = kind;
        l->field = field;
        l->len = len;
        if (o)
            memcpy(l->old_v, o, len ? len : 0);
        if (w)
            memcpy(l->new_v, w, len ? len : 0);
    }
    return n + 1;
}

/* the fields of one entry that differ, as CHANGED lines */
static int diff_fields(const u8 *raw, const struct gpt_entry *e, u32 idx, bool uniq_too, struct apple_diff_line *out, int max, int n)
{
    u8 b[8];

    if (memcmp(raw, e->type, 16))
        n = put(out, max, n, idx, APPLE_CHANGED, APPLE_F_TYPE, 16, raw, e->type);
    if (uniq_too && memcmp(raw + 16, e->uniq, 16))
        n = put(out, max, n, idx, APPLE_CHANGED, APPLE_F_UNIQUE, 16, raw + 16, e->uniq);
    if (ld64(raw + 32) != e->first) {
        st64(b, e->first);
        n = put(out, max, n, idx, APPLE_CHANGED, APPLE_F_FIRST, 8, raw + 32, b);
    }
    if (ld64(raw + 40) != e->last) {
        st64(b, e->last);
        n = put(out, max, n, idx, APPLE_CHANGED, APPLE_F_LAST, 8, raw + 40, b);
    }
    if (ld64(raw + 48) != e->attr) {
        st64(b, e->attr);
        n = put(out, max, n, idx, APPLE_CHANGED, APPLE_F_ATTR, 8, raw + 48, b);
    }
    if (memcmp(raw + 56, e->name, 72))
        n = put(out, max, n, idx, APPLE_CHANGED, APPLE_F_NAME, 72, raw + 56, (const u8 *)e->name);
    return n;
}

int apple_diff(const struct obslot_view *s, const struct gpt_view *v, struct apple_diff_line *out, int max)
{
    bool slot_paired[OBSLOT_MAX_APPLE] = {0};
    bool live_paired[GPT_MAX_ENTRIES] = {0};
    u32 count = s->apple_count < OBSLOT_MAX_APPLE ? s->apple_count : OBSLOT_MAX_APPLE;
    int n = 0;

    /* 1: same unique GUID */
    for (u32 j = 0; j < count; j++) {
        const u8 *raw = s->apple_entries[j];
        for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
            if (live_paired[i] || !live_apple(s, &v->e[i]) || memcmp(raw + 16, v->e[i].uniq, 16))
                continue;
            slot_paired[j] = live_paired[i] = true;
            n = diff_fields(raw, &v->e[i], j, false, out, max, n);
            break;
        }
    }
    /* 2: what is left, same type and range: the unique GUID was rewritten */
    for (u32 j = 0; j < count; j++) {
        const u8 *raw = s->apple_entries[j];
        if (slot_paired[j])
            continue;
        for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
            if (live_paired[i] || !live_apple(s, &v->e[i]) || memcmp(raw, v->e[i].type, 16) || ld64(raw + 32) != v->e[i].first ||
                ld64(raw + 40) != v->e[i].last)
                continue;
            slot_paired[j] = live_paired[i] = true;
            n = diff_fields(raw, &v->e[i], j, true, out, max, n);
            break;
        }
    }
    for (u32 j = 0; j < count; j++)
        if (!slot_paired[j])
            n = put(out, max, n, j, APPLE_REMOVED, APPLE_F_NONE, 0, NULL, NULL);
    for (u32 i = 0; i < GPT_MAX_ENTRIES; i++) {
        if (live_paired[i] || !live_apple(s, &v->e[i]))
            continue;
        n = put(out, max, n, i, APPLE_ADDED, APPLE_F_NONE, 0, NULL, NULL);
    }
    return n;
}

void apple_accept_value(const u8 install_id[16], const u8 live_sha[32], u8 out[APPLE_ACCEPT_LEN])
{
    memcpy(out, APPLE_ACCEPT_TAG, 6);
    memcpy(out + 6, install_id, 16);
    memcpy(out + 22, live_sha, 32);
}

bool apple_accept_ok(const u8 live_sha[32], const u8 install_id[16], const u8 *nv_val, u32 nv_len)
{
    u8 want[APPLE_ACCEPT_LEN];
    u8 diff = 0;

    if (!nv_val || nv_len != APPLE_ACCEPT_LEN)
        return false;
    apple_accept_value(install_id, live_sha, want);
    for (u32 i = 0; i < APPLE_ACCEPT_LEN; i++)
        diff |= want[i] ^ nv_val[i];
    return diff == 0;
}
