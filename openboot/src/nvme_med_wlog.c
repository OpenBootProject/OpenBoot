/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "nvme_med_wlog.h"
#include "string.h"
#include "dbg/dbg_util.h"

#define ENTRY 128u
#define NO_SLOT 0xFFu
#define WINDOW_US 2000000ull
#define LINES_PER_WINDOW 64u
#define HDR_TAIL 512u /* the header proper is 92 bytes; Setup rewrites what lies behind it, the policy ignores it */

static const char *const class_name[WLC_N] = {"PMBR", "PGPT-H", "PGPT-E", "BGPT-E", "BGPT-H", "WIN", "WIN-GAP", "APPLE", "OBLLLOG", "FREE"};
static const u8 raw_class[GPT_RAW_LBAS] = {WLC_PMBR, WLC_PGPT_H, WLC_PGPT_E, WLC_PGPT_E, WLC_PGPT_E, WLC_PGPT_E,
                                           WLC_BGPT_E, WLC_BGPT_E, WLC_BGPT_E, WLC_BGPT_E, WLC_BGPT_H};

const char *wlog_class_name(u8 cls)
{
    return cls < WLC_N ? class_name[cls] : "?";
}

static u64 ld(const u8 *p, u32 n)
{
    u64 v = 0;
    for (u32 i = n; i-- > 0;)
        v = v << 8 | p[i];
    return v;
}

/* a used slot has a type GUID and a range that is not backwards */
static bool used(const struct gpt_entry *e)
{
    if (e->first > e->last)
        return false;
    for (u32 i = 0; i < 16; i++) {
        if (e->type[i])
            return true;
    }
    return false;
}

static u32 n_entries(const struct wlog_map *m)
{
    u32 n = gpt_src_hdr(m->v)->n_entries;
    return n < GPT_MAX_ENTRIES ? n : GPT_MAX_ENTRIES;
}

/* the first used entry that contains lba, or -1 */
static int entry_at(const struct wlog_map *m, u64 lba)
{
    for (u32 s = 0; s < n_entries(m); s++) {
        const struct gpt_entry *e = &m->v->e[s];
        if (used(e) && e->first <= lba && lba <= e->last)
            return (int)s;
    }
    return -1;
}

static void classify(const struct wlog_map *m, u64 lba, u8 *cls, u8 *slot)
{
    int i = gpt_raw_index(m->raw, lba);
    *slot = NO_SLOT;
    if (i >= 0) {
        *cls = raw_class[i];
        return;
    }
    int s = entry_at(m, lba);
    if (s >= 0) {
        const struct gpt_entry *e = &m->v->e[s];
        if (m->obl_uniq && !memcmp(e->uniq, m->obl_uniq, 16)) {
            *cls = WLC_OBLLLOG;
        } else {
            *cls = e->first >= m->win_first && e->last <= m->win_last ? WLC_WIN : WLC_APPLE;
            *slot = (u8)s;
        }
        return;
    }
    *cls = m->win_first <= lba && lba <= m->win_last ? WLC_WIN_GAP : WLC_FREE;
}

static u64 first_after(u64 p, u64 b, u64 c)
{
    return c > p && c < b ? c : b;
}

/* the class is constant from p up to the next LBA where an entry, the window or a GPT block starts or ends; end bounds the search */
static u64 next_boundary(const struct wlog_map *m, u64 p, u64 end)
{
    u64 b = end;
    for (u32 i = 0; i < GPT_RAW_LBAS; i++) {
        u64 l = gpt_raw_lba(m->raw->bak_arr_lba, m->raw->bak_hdr_lba, i);
        b = first_after(p, b, l);
        b = first_after(p, b, l + 1);
    }
    for (u32 s = 0; s < n_entries(m); s++) {
        const struct gpt_entry *e = &m->v->e[s];
        if (used(e)) {
            b = first_after(p, b, e->first);
            b = first_after(p, b, e->last + 1);
        }
    }
    b = first_after(p, b, m->win_first);
    return first_after(p, b, m->win_last + 1);
}

u32 wlog_split(const struct wlog_map *m, u64 lba, u32 n, struct wlog_piece *out, u32 cap)
{
    u32 count = 0;
    u64 end = lba + n;
    if (end < lba)
        return cap + 1; /* a span past 2^64 is malformed: never log it as nothing */
    for (u64 p = lba; p < end;) {
        struct wlog_piece c = {p, (u32)(next_boundary(m, p, end) - p), 0, 0};
        classify(m, p, &c.cls, &c.slot);
        p += c.n;
        if (count && out[count - 1].cls == c.cls && out[count - 1].slot == c.slot && out[count - 1].lba + out[count - 1].n == c.lba) {
            out[count - 1].n += c.n;
        } else if (count < cap) {
            out[count++] = c;
        } else {
            return cap + 1;
        }
    }
    return count;
}

int wlog_line(char *out, u32 cap, const char *prefix, const struct wlog_piece *p, u32 seq)
{
    int len = dbg_snprintf(out, cap, "%s w lba=0x%llx n=%u class=%s", prefix, (unsigned long long)p->lba, p->n, wlog_class_name(p->cls));
    if (len >= 0 && (u32)len < cap && p->slot != NO_SLOT)
        len += dbg_snprintf(out + len, cap - (u32)len, ":%u", p->slot);
    if (len >= 0 && (u32)len < cap)
        len += dbg_snprintf(out + len, cap - (u32)len, " seq=%u", seq);
    return len >= 0 && (u32)len < cap ? len : -1;
}

struct field {
    const char *name;
    u8 off, len;
};

static const struct field entry_fields[] = {{"type", 0, 16}, {"uniq", 16, 16}, {"first", 32, 8}, {"last", 40, 8}, {"attr", 48, 8}, {"name", 56, 72}};
static const struct field hdr_fields[] = {{"sig", 0, 8},    {"rev", 8, 4},    {"size", 12, 4},    {"my", 24, 8},      {"alt", 32, 8},
                                          {"first", 40, 8}, {"last", 48, 8},  {"disk", 56, 16},   {"entries", 72, 8}, {"count", 80, 4},
                                          {"esize", 84, 4}, {"crc", 16, 4},   {"acrc", 88, 4}};

/* a field's bytes as text: 16 bytes is a GUID, 72 bytes a UTF-16 name, anything else a number */
static void field_text(char *out, u32 cap, const struct field *f, const u8 *p)
{
    if (f->len == 16) {
        gpt_fmt_guid(p, out, cap);
    } else if (f->len == 72) {
        u32 n = 0;
        for (u32 i = 0; i < 36 && n + 1 < cap; i++) {
            u16 c = (u16)ld(p + 2 * i, 2);
            if (!c)
                break;
            out[n++] = c >= 0x20 && c < 0x7f ? (char)c : '?';
        }
        out[n] = 0;
    } else {
        dbg_snprintf(out, cap, "0x%llx", (unsigned long long)ld(p, f->len));
    }
}

static u32 diff_fields(const char *prefix, const char *stem, const struct field *f, u32 nf, const u8 *old, const u8 *new,
                       void (*emit)(void *ctx, const char *line), void *ctx)
{
    u32 lines = 0;
    for (u32 i = 0; i < nf; i++) {
        char a[48], b[48], line[160];
        if (!memcmp(old + f[i].off, new + f[i].off, f[i].len))
            continue;
        field_text(a, sizeof(a), &f[i], old + f[i].off);
        field_text(b, sizeof(b), &f[i], new + f[i].off);
        dbg_snprintf(line, sizeof(line), "%s %s field %s %s->%s", prefix, stem, f[i].name, a, b);
        emit(ctx, line);
        lines++;
    }
    return lines;
}

static u32 nonzero(const u8 *p, u32 n)
{
    u32 c = 0;
    for (u32 i = 0; i < n; i++)
        c += p[i] != 0;
    return c;
}

static u32 diff_header(const char *prefix, const char *which, const u8 *old, const u8 *new, void (*emit)(void *ctx, const char *line),
                       void *ctx)
{
    char stem[24], line[96];
    u32 lines;
    dbg_snprintf(stem, sizeof(stem), "gpt hdr %s", which);
    lines = diff_fields(prefix, stem, hdr_fields, sizeof(hdr_fields) / sizeof(hdr_fields[0]), old, new, emit, ctx);
    if (memcmp(old + HDR_TAIL, new + HDR_TAIL, 4096 - HDR_TAIL)) {
        dbg_snprintf(line, sizeof(line), "%s %s field tail nonzero=%u->%u", prefix, stem, nonzero(old + HDR_TAIL, 4096 - HDR_TAIL),
                     nonzero(new + HDR_TAIL, 4096 - HDR_TAIL));
        emit(ctx, line);
        lines++;
    }
    return lines;
}

u32 wlog_gpt_diff(const struct gpt_raw *ref, u32 idx, const u8 *blk, const char *prefix, void (*emit)(void *ctx, const char *line), void *ctx)
{
    u32 lines = 0;
    if (idx >= GPT_RAW_LBAS)
        return 0;
    const u8 *old = ref->blk[idx];
    if (idx == 0) {
        u32 n = 0, first = 0;
        for (u32 i = 0; i < 4096; i++) {
            if (old[i] == blk[i])
                continue;
            if (!n)
                first = i;
            n++;
        }
        if (n) {
            char line[96];
            dbg_snprintf(line, sizeof(line), "%s gpt pmbr changed bytes=%u first=%u", prefix, n, first);
            emit(ctx, line);
            lines = 1;
        }
    } else if (idx == 1 || idx == GPT_RAW_LBAS - 1) {
        lines = diff_header(prefix, idx == 1 ? "pri" : "bak", old, blk, emit, ctx);
    } else {
        u32 base = (idx < 6 ? idx - 2 : idx - 6) * (4096 / ENTRY);
        for (u32 s = 0; s < 4096 / ENTRY; s++) {
            char stem[24];
            dbg_snprintf(stem, sizeof(stem), "gpt slot %u", base + s);
            lines += diff_fields(prefix, stem, entry_fields, sizeof(entry_fields) / sizeof(entry_fields[0]), old + s * ENTRY,
                                 blk + s * ENTRY, emit, ctx);
        }
    }
    return lines;
}

void wlog_agg_add(struct wlog_agg *a, const struct wlog_piece *p)
{
    a->blocks[p->cls] += p->n;
    a->writes[p->cls]++;
}

bool wlog_agg_due(const struct wlog_agg *a, u64 now_us)
{
    return now_us >= a->last_us && now_us - a->last_us >= WINDOW_US; /* a clock that steps back is never due */
}

bool wlog_agg_idle(const struct wlog_agg *a)
{
    for (u32 c = 0; c < WLC_N; c++)
        if (a->writes[c])
            return false;
    return true;
}

int wlog_agg_line(char *out, u32 cap, const char *prefix, const struct wlog_agg *a)
{
    int len = dbg_snprintf(out, cap, "%s agg", prefix);
    for (u32 c = 0; c < WLC_N && len >= 0 && (u32)len < cap; c++)
        len += dbg_snprintf(out + len, cap - (u32)len, " %s=%llu/%u", class_name[c], (unsigned long long)a->blocks[c], a->writes[c]);
    if (len >= 0 && (u32)len < cap)
        len += dbg_snprintf(out + len, cap - (u32)len, " dropped=%u", a->dropped);
    return len >= 0 && (u32)len < cap ? len : -1;
}

void wlog_agg_roll(struct wlog_agg *a, u64 now_us)
{
    memset(a->blocks, 0, sizeof(a->blocks));
    memset(a->writes, 0, sizeof(a->writes));
    a->last_us = now_us;
    a->lines_window = 0;
}

bool wlog_line_allowed(struct wlog_agg *a)
{
    if (a->lines_window < LINES_PER_WINDOW) {
        a->lines_window++;
        return true;
    }
    a->dropped++;
    return false;
}
