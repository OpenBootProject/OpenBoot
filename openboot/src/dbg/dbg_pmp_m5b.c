/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See dbg_pmp_m5b.h. Pure policy: no IO, no globals, no write path. The firmware binding in dbg_mon.c performs the
 * at most two stores, the no-write DART adoption and the single RUN through rtkit_boot_bounded. */
#include "dbg/dbg_pmp_m5b.h"
#include "dbg/dbg_util.h"
#include <stdarg.h>
#include <string.h>

struct out {
    char *buf;
    size_t cap, len;
};

static void __attribute__((format(printf, 2, 3))) add(struct out *o, const char *fmt, ...)
{
    va_list ap;
    size_t left = o->cap - o->len;
    int n;

    if (left <= 1)
        return;
    va_start(ap, fmt);
    n = dbg_vsnprintf(o->buf + o->len, (u32)left, fmt, ap);
    va_end(ap);
    o->len += (size_t)n < left ? (size_t)n : left - 1;
}

/* a cut text still ends in a newline */
static size_t finish(struct out *o)
{
    if (o->cap < 2) {
        o->buf[0] = 0;
        return 0;
    }
    if (o->len == 0 || o->buf[o->len - 1] != '\n') {
        if (o->len == o->cap - 1)
            o->len--;
        o->buf[o->len++] = '\n';
    }
    o->buf[o->len] = 0;
    return o->len;
}

static u32 le32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

bool pmp_m5b_attempt_begin(struct pmp_m5b_attempt *st)
{
    if (st->attempted)
        return false;
    st->attempted = 1;
    return true;
}

/* The M5A-validated tag table (hw/runs/pmp-m5a/probe-1.txt; the KC run pmp-m5a-ro2 is identical except the two
 * excluded payloads). The payload bytes are in MEMORY order, exactly as the probe prints them: `payload=0x01000000`
 * is the byte string 01 00 00 00 (the LE word 1), not the integer 0x01000000. The sums fill the span exactly:
 * 58*8 + 321 payload bytes = 0x311. */
const struct pmp_m5b_m5a_tag pmp_m5b_m5a_tags[DBG_PMP_M5B_NTAGS] = {
    {{'G', 'K', 'T', 'S'}, 8, {0}},                                        /* 0: per-boot, not pinned */
    {{'D', 'I', 'V', 'D'}, 4, {0}},                                        /* 1 */
    {{'P', 'A', 'C', 'D'}, 4, {0}},                                        /* 2 */
    {{'S', 'T', 'S', 'D'}, 4, {0}},                                        /* 3 */
    {{'S', 'T', 'S', 'B'}, 4, {0}},                                        /* 4 */
    {{'S', 'T', 'S', 'U'}, 4, {0}},                                        /* 5 */
    {{'S', 'T', 'S', 'P'}, 4, {0}},                                        /* 6 */
    {{'S', 'X', 'G', 'A'}, 4, {0}},                                        /* 7 */
    {{'T', 'S', 'E', 'T'}, 4, {0}},                                        /* 8 */
    {{'D', 'I', 'D', 'B'}, 4, {0}},                                        /* 9 */
    {{'E', 'C', 'R', 'T'}, 4, {0x01, 0x00, 0x00, 0x00}},                   /* 10 */
    {{'V', 'E', 'T', 'R'}, 4, {0x01, 0x00, 0x00, 0x00}},                   /* 11 */
    {{'D', 'R', 'V', 'O'}, 4, {0x01, 0x00, 0x00, 0x00}},                   /* 12 */
    {{'D', 'H', 'C', 'D'}, 4, {0}},                                        /* 13 */
    {{'_', 'C', 'M', 'P'}, 4, {0}},                                        /* 14 */
    {{'V', 'C', 'M', 'P'}, 4, {0}},                                        /* 15 */
    {{'B', 'C', 'M', 'P'}, 4, {0}},                                        /* 16 */
    {{'M', 'C', 'M', 'P'}, 4, {0}},                                        /* 17 */
    {{'X', 'C', 'M', 'P'}, 4, {0}},                                        /* 18 */
    {{'R', 'A', 'V', 'C'}, 4, {0}},                                        /* 19 */
    {{'D', 'W', 'W', 'B'}, 4, {0}},                                        /* 20 */
    {{'E', 'P', 'M', 'P'}, 8, {0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00}},/* 21 */
    {{'L', 'L', 'T', 'R'}, 1, {0x01}},                                     /* 22 */
    {{'A', 'R', 'c', 'M'}, 4, {0x00, 0x40, 0x00, 0x00}},                   /* 23 */
    {{'D', 'I', 'L', 'S'}, 8, {0}},                                        /* 24 */
    {{'S', 'R', 'S', 'A'}, 8, {0}},                                        /* 25 */
    {{'G', 'F', 'C', 'M'}, 8, {0}},                                        /* 26 */
    {{'S', 'S', 'S', 'C'}, 8, {0}},                                        /* 27 */
    {{'q', 'F', '8', 'v'}, 4, {0}},                                        /* 28 */
    {{'L', 'R', 'S', 'D'}, 1, {0}},                                        /* 29 */
    {{'S', 'V', 'S', 'D'}, 8, {0}},                                        /* 30 */
    {{'L', 'C', 'S', 'D'}, 8, {0}},                                        /* 31 */
    {{'Z', 'S', 'T', 'R'}, 4, {0x00, 0x10, 0x0f, 0x00}},                   /* 32 */
    {{'B', 'P', 'T', 'P'}, 8, {0}},                                        /* 33 */
    {{'T', 'N', 'G', 'I'}, 1, {0}},                                        /* 34 */
    {{'o', 'e', 'N', 'S'}, 1, {0}},                                        /* 35 */
    {{'S', 'E', 'B', 'C'}, 8, {0}},                                        /* 36 */
    {{'E', 'C', 'A', 'P'}, 8, {0}},                                        /* 37: per-boot, not pinned */
    {{'B', 'V', 'T', 'P'}, 8, {0}},                                        /* 38 */
    {{'s', 'P', '1', 'T'}, 8, {0}},                                        /* 39 */
    {{'B', 't', 'p', 'G'}, 8, {0}},                                        /* 40 */
    {{'S', 't', 'p', 'G'}, 8, {0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},/* 41 */
    {{'B', 'l', 'p', 'P'}, 8, {0}},                                        /* 42 */
    {{'S', 'P', 'T', 'P'}, 8, {0}},                                        /* 43 */
    {{'S', 'Z', 'S', 'D'}, 8, {0}},                                        /* 44 */
    {{'L', 'Z', 'S', 'D'}, 8, {0}},                                        /* 45 */
    {{'S', '2', 'x', 'G'}, 8, {0}},                                        /* 46 */
    {{'S', 'N', 'U', 'T'}, 8, {0x08, 0x9d, 0x07, 0x01, 0x00, 0x00, 0x00, 0x00}},/* 47 */
    {{'Z', 'N', 'U', 'T'}, 4, {0xa0, 0x06, 0x00, 0x00}},                   /* 48 */
    {{'O', 'T', 'T', 'R'}, 8, {0}},                                        /* 49 */
    {{'_', 'C', 'O', 'S'}, 4, {0x50, 0x60, 0x00, 0x00}},                   /* 50 */
    {{'R', 'C', 'O', 'S'}, 4, {0x11, 0x00, 0x00, 0x00}},                   /* 51 */
    {{'d', 'A', 'p', 'C'}, 8, {0x00, 0x00, 0x80, 0x84, 0x02, 0x00, 0x00, 0x00}},/* 52 */
    {{'d', 'A', 'r', 'W'}, 8, {0x00, 0x00, 0xe0, 0x84, 0x02, 0x00, 0x00, 0x00}},/* 53 */
    {{'f', 'V', 'E', 'D'}, 1, {0}},                                        /* 54 */
    {{'G', 'L', 'F', 'p'}, 8, {0}},                                        /* 55 */
    {{'A', 'B', 'O', 'I'}, 8, {0}},                                        /* 56 */
    {{'Z', 'S', 'O', 'I'}, 4, {0}},                                        /* 57 */
};

/* 0 when tag `idx` of the walk structurally matches the M5A table entry: same key, same payload size, and (except
 * the two per-boot indices) the same payload bytes. Shared with the M5C1 walk. */
bool pmp_m5b_span_tag_is_m5a(u32 idx, const u8 *tag, u32 size)
{
    const struct pmp_m5b_m5a_tag *want = &pmp_m5b_m5a_tags[idx];

    if (memcmp(tag, want->key, 4) != 0 || size != want->size)
        return false;
    if (idx == DBG_PMP_M5B_GKTS_IDX || idx == DBG_PMP_M5B_ECAP_IDX)
        return true;
    return memcmp(tag + 8, want->payload, size) == 0;
}

int pmp_m5b_layout_check(u32 span_off, u32 span_size, const u8 *head, u32 head_len)
{
    if (span_off != DBG_PMP_M5B_SPAN_OFF)
        return 1;
    if (span_size != DBG_PMP_M5B_SPAN_SIZE)
        return 2;
    if (!head || head_len < DBG_PMP_M5B_HEAD_BYTES || head[0] != DBG_PMP_M5B_HEAD0 || head[1] != DBG_PMP_M5B_HEAD1 ||
        head[2] != DBG_PMP_M5B_HEAD2 || head[3] != DBG_PMP_M5B_HEAD3)
        return 3;
    return 0;
}

int pmp_m5b_span_parse(const u8 *span, u32 span_size, struct pmp_m5b_plan *plan)
{
    u32 pos = 0, ntags = 0, didb_seen = 0, divd_seen = 0;

    if (!span || !plan)
        return 3;
    memset(plan, 0, sizeof *plan);
    plan->didb_off = plan->divd_off = ~0u;
    plan->bad_tag = plan->bad_off = ~0u;
    while (pos + 8 <= span_size) {
        const u8 *p = span + pos;
        u32 size = le32(p + 4);
        u32 slot, i;
        bool printable = true;

        for (i = 0; i < 4; i++)
            printable &= p[i] >= 0x20 && p[i] <= 0x7e;
        plan->bad_tag = ntags; /* diagnostic: the tag under test, cleared on success */
        plan->bad_off = pos;
        if (!printable)
            return 3;
        if ((u64)pos + 8 + size > span_size)
            return 2;
        if (ntags >= DBG_PMP_M5B_NTAGS || !pmp_m5b_span_tag_is_m5a(ntags, p, size)) {
            return 6; /* not the M5A structure: key, size, order or a pinned value */
        }
        if (memcmp(p, "DIDB", 4) == 0)
            slot = 1;
        else if (memcmp(p, "DIVD", 4) == 0)
            slot = 2;
        else
            slot = 0;
        if (slot) {
            u32 *seen = slot == 1 ? &didb_seen : &divd_seen;
            u32 *off = slot == 1 ? &plan->didb_off : &plan->divd_off;
            u32 *cur = slot == 1 ? &plan->didb_cur : &plan->divd_cur;

            if (*seen)
                return 4; /* a duplicated patch target is ambiguous, refuse */
            if (size != 4)
                return 5;
            *seen = 1;
            *off = pos + 8;
            *cur = le32(p + 8);
        }
        ntags++;
        pos += 8 + size;
    }
    plan->bad_tag = ntags;
    plan->bad_off = pos;
    if (pos < span_size)
        return 1;
    if (ntags != DBG_PMP_M5B_NTAGS) {
        return 6; /* the count fell short of the M5A structure */
    }
    if (!didb_seen || !divd_seen)
        return 4;
    plan->bad_tag = plan->bad_off = ~0u;
    plan->ntags = ntags;
    plan->didb_store = plan->didb_cur != DBG_PMP_M5B_DIDB_VALUE;
    plan->divd_store = plan->divd_cur != DBG_PMP_M5B_DIVD_VALUE;
    return 0;
}

size_t pmp_m5b_tag_diag_format(const char *pfx, u32 idx, u32 off, const u8 *span, u32 span_size, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    u32 i;

    if (cap == 0)
        return 0;
    if (!span || off > span_size) {
        add(&o, "%s: observed tag[%u]: no position\n", pfx, idx);
    } else if (span_size - off < 8) {
        add(&o, "%s: observed tag[%u] off=0x%03x: end of span, %u byte%s left", pfx, idx, off, span_size - off,
            span_size - off == 1 ? "" : "s");
        for (i = off; i < span_size; i++)
            add(&o, "%s%02x", i == off ? " 0x" : "", span[i]);
        add(&o, "\n");
    } else {
        const u8 *p = span + off;
        u32 size = le32(p + 4), pay = span_size - off - 8;

        if (pay > size)
            pay = size;
        if (pay > sizeof pmp_m5b_m5a_tags[0].payload)
            pay = sizeof pmp_m5b_m5a_tags[0].payload;
        add(&o, "%s: observed tag[%u] off=0x%03x key=", pfx, idx, off);
        for (i = 0; i < 4; i++)
            add(&o, "%c", p[i] >= 0x20 && p[i] <= 0x7e ? p[i] : '?');
        add(&o, " (%02x%02x%02x%02x) size=%u", p[0], p[1], p[2], p[3], size);
        if (pay) {
            add(&o, " payload=0x");
            for (i = 0; i < pay; i++)
                add(&o, "%02x", p[8 + i]);
        }
        add(&o, "\n");
    }
    if (idx >= DBG_PMP_M5B_NTAGS) {
        add(&o, "%s: expect   no tag[%u]: exactly %u tags filling 0x%03x bytes\n", pfx, idx, (u32)DBG_PMP_M5B_NTAGS,
            (u32)DBG_PMP_M5B_SPAN_SIZE);
    } else {
        const struct pmp_m5b_m5a_tag *w = &pmp_m5b_m5a_tags[idx];

        add(&o, "%s: expect   tag[%u] key=%c%c%c%c (%02x%02x%02x%02x) size=%u", pfx, idx, w->key[0], w->key[1],
            w->key[2], w->key[3], (u8)w->key[0], (u8)w->key[1], (u8)w->key[2], (u8)w->key[3], (u32)w->size);
        if (idx == DBG_PMP_M5B_GKTS_IDX || idx == DBG_PMP_M5B_ECAP_IDX) {
            add(&o, " payload=any (per-boot)");
        } else {
            add(&o, " payload=0x");
            for (i = 0; i < w->size; i++)
                add(&o, "%02x", w->payload[i]);
        }
        add(&o, "\n");
    }
    return finish(&o);
}

bool pmp_m5b_dart_matches(u32 tcr, u32 ttbr, u32 protect, u32 enable_streams)
{
    return tcr == DBG_PMP_M5B_DART_TCR && ttbr == DBG_PMP_M5B_DART_TTBR && protect == DBG_PMP_M5B_DART_PROTECT &&
           enable_streams == DBG_PMP_M5B_DART_STREAMS;
}

size_t pmp_m5b_plan_format(const struct pmp_m5b_plan *plan, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    u32 stores;

    if (cap == 0)
        return 0;
    if (!plan) {
        add(&o, "pmp-m5b: no plan\n");
        return finish(&o);
    }
    add(&o, "pmp-m5b: patch DIDB pa=0x%lx cur=0x%08x -> 0x%08x %s\n",
        (unsigned long)(DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF + plan->didb_off), plan->didb_cur,
        (u32)DBG_PMP_M5B_DIDB_VALUE, plan->didb_store ? "store" : "ok (no store)");
    add(&o, "pmp-m5b: patch DIVD pa=0x%lx cur=0x%08x -> 0x%08x %s\n",
        (unsigned long)(DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF + plan->divd_off), plan->divd_cur,
        (u32)DBG_PMP_M5B_DIVD_VALUE, plan->divd_store ? "store" : "ok (no store)");
    stores = plan->didb_store + plan->divd_store;
    add(&o, "pmp-m5b: %u tags, %u store%s\n", plan->ntags, stores, stores == 1 ? "" : "s");
    return finish(&o);
}
