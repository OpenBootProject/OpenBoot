/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* See dbg_pmp_m5c.h. Pure policy: no IO, no globals, no write path. The firmware binding in dbg_mon.c performs the
 * at most six stores and the mailbox post; the main core owns the protocol. */
#include "dbg/dbg_pmp_m5c.h"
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

bool pmp_m5c_attempt_begin(struct pmp_m5c_attempt *st)
{
    if (st->attempted)
        return false;
    st->attempted = 1;
    return true;
}

static u32 le32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* the macOS-parity sextet, in the plan's order: key, target value */
static const struct {
    char key[4];
    u32 value;
} m5c_targets[DBG_PMP_M5C_NTAGS] = {
    {"DIDB", DBG_PMP_M5C_DIDB_VALUE}, {"DIVD", DBG_PMP_M5C_DIVD_VALUE}, {"_CMP", DBG_PMP_M5C__CMP_VALUE},
    {"VCMP", DBG_PMP_M5C_VCMP_VALUE}, {"BCMP", DBG_PMP_M5C_BCMP_VALUE}, {"MCMP", DBG_PMP_M5C_MCMP_VALUE},
};

static const char *const m5c_key_names[DBG_PMP_M5C_NTAGS] = {"DIDB", "DIVD", "_CMP", "VCMP", "BCMP", "MCMP"};

int pmp_m5c_span_parse(const u8 *span, u32 span_size, struct pmp_m5c_plan *plan)
{
    u8 seen[DBG_PMP_M5C_NTAGS] = {0};
    u32 pos = 0, ntags = 0;

    if (!span || !plan)
        return 3;
    memset(plan, 0, sizeof *plan);
    plan->bad_tag = plan->bad_off = ~0u;
    for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++)
        plan->tag[i].off = ~0u;
    while (pos + 8 <= span_size) {
        const u8 *p = span + pos;
        u32 size = le32(p + 4), slot = DBG_PMP_M5C_NTAGS, i;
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
        for (i = 0; i < DBG_PMP_M5C_NTAGS; i++)
            if (memcmp(p, m5c_targets[i].key, 4) == 0) {
                slot = i;
                break;
            }
        if (slot < DBG_PMP_M5C_NTAGS) {
            if (seen[slot])
                return 4; /* a duplicated target is ambiguous, refuse */
            if (size != 4)
                return 5;
            seen[slot] = 1;
            plan->tag[slot].off = pos + 8;
            plan->tag[slot].cur = le32(p + 8);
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
    for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++)
        if (!seen[i])
            return 4;
    plan->bad_tag = plan->bad_off = ~0u;
    plan->ntags = ntags;
    for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++)
        plan->tag[i].store = plan->tag[i].cur != m5c_targets[i].value;
    return 0;
}

size_t pmp_m5c_plan_format(const struct pmp_m5c_plan *plan, char *buf, size_t cap)
{
    struct out o = {buf, cap, 0};
    u32 stores = 0;

    if (cap == 0)
        return 0;
    if (!plan) {
        add(&o, "pmp-m5c: no plan\n");
        return finish(&o);
    }
    for (u32 i = 0; i < DBG_PMP_M5C_NTAGS; i++) {
        add(&o, "pmp-m5c: patch %s pa=0x%lx cur=0x%08x -> 0x%08x %s\n", m5c_key_names[i],
            (unsigned long)(DBG_PMP_M5A_SRAM_PA + DBG_PMP_M5B_SPAN_OFF + plan->tag[i].off), plan->tag[i].cur,
            m5c_targets[i].value, plan->tag[i].store ? "store" : "ok (no store)");
        stores += plan->tag[i].store;
    }
    add(&o, "pmp-m5c: %u tags, %u store%s\n", plan->ntags, stores, stores == 1 ? "" : "s");
    return finish(&o);
}
