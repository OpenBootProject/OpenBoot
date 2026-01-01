/* SPDX-License-Identifier: GPL-2.0-or-later
 * SPDX-FileCopyrightText: 2026 Sasha Kot */
#include "devanalyze.h"
#include "devcomp.h"

#define MAX_DEPTH 16
#define PATH_MAX_LEN 128

struct ctx {
    const u8 *base;
    u32 size;
    struct da_report *r;
    u64 seen; /* bit i: a node matched devcomp_table[i] under its path_prefix */
    char path[PATH_MAX_LEN];
    bool have_chip, have_board;
};

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static u32 slen(const char *s)
{
    u32 n = 0;

    while (s[n])
        n++;
    return n;
}

static void put(char *dst, u32 cap, const char *src, u32 n)
{
    u32 i = 0;

    for (; i < n && i + 1 < cap && src[i]; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

static bool starts_with(const char *s, const char *p)
{
    for (; *p; s++, p++)
        if (*s != *p)
            return false;
    return true;
}

static bool equals(const char *a, const char *b)
{
    for (; *a && *a == *b; a++, b++)
        ;
    return *a == *b;
}

/* A property name field is 32 bytes, NUL padded: equal to the literal and ending there. */
static bool equals_n(const char *field, const char *lit)
{
    for (u32 i = 0; i < 32; i++) {
        if (field[i] != lit[i])
            return false;
        if (!lit[i])
            return true;
    }
    return false;
}

/* Row priority when the table is full: a missing or mismatched component outranks an unknown node, which outranks a
 * green row. A new row displaces the last row of the lowest priority below its own, else it is dropped. */
static u32 prio(u32 colour, const char *component)
{
    if (colour == DC_GREEN)
        return 0;
    if (colour == DC_YELLOW)
        return 2;
    return component ? 3 : 1;
}

/* Add a classified node: the counts always, a row when there is room or a lower-priority row to displace. */
static void add_row(struct da_report *r, u32 colour, bool needed, const char *path, const char *compat, u32 clen,
                    const char *component)
{
    struct da_row *row;

    if (colour == DC_GREEN)
        r->n_green++;
    else if (colour == DC_YELLOW)
        r->n_yellow++;
    else
        r->n_red++;
    if (r->n_rows < DA_MAX_ROWS) {
        row = &r->rows[r->n_rows++];
    } else {
        u32 want = prio(colour, component), best = want, at = DA_MAX_ROWS;

        for (u32 i = r->n_rows; i > 0; i--) {
            u32 p = prio(r->rows[i - 1].colour, r->rows[i - 1].component);

            if (p < best) {
                best = p;
                at = i - 1;
            }
        }
        r->n_dropped++; /* the new row or the displaced one */
        if (at == DA_MAX_ROWS)
            return;
        row = &r->rows[at];
    }
    row->colour = (u8)colour;
    row->needed = needed;
    put(row->path, sizeof(row->path), path, slen(path));
    put(row->compat, sizeof(row->compat), compat, clen);
    row->component = component;
}

/* Walk the node at off. mode: 0 other, 1 /chosen, 2 below /arm-io. plen = length of the parent path in x->path.
 * *end = the offset after the node and its children. */
static int walk(struct ctx *x, u32 off, int depth, int mode, u32 plen, u32 *end)
{
    const u8 *b = x->base;
    u32 size = x->size, np, nc;
    const char *name = NULL, *compat = NULL;
    u32 name_len = 0, compat_len = 0, reg_len = 0;
    bool have_reg = false;
    u32 chip = 0, board = 0;
    bool have_chip = false, have_board = false;

    if (depth > MAX_DEPTH || off > size || size - off < 8)
        return DA_E_FORMAT;
    np = rd32(b + off);
    nc = rd32(b + off + 4);
    off += 8;
    /* each property takes at least 36 bytes, each child at least 8: a count that cannot fit is a bad header */
    if (np > (size - off) / 36 || nc > (size - off) / 8)
        return DA_E_FORMAT;
    for (u32 i = 0; i < np; i++) {
        u32 n;
        const char *pn = (const char *)b + off;

        if (size - off < 36)
            return DA_E_FORMAT;
        n = rd32(b + off + 32) & 0x7fffffffu;
        if (n > size - off - 36)
            return DA_E_FORMAT;
        if (equals_n(pn, "name")) {
            name = (const char *)b + off + 36;
            name_len = n;
        } else if (equals_n(pn, "compatible")) {
            compat = (const char *)b + off + 36;
            compat_len = n;
        } else if (equals_n(pn, "reg")) {
            have_reg = true;
            reg_len = n;
        } else if (equals_n(pn, "chip-id") && n == 4) {
            chip = rd32(b + off + 36);
            have_chip = true;
        } else if (equals_n(pn, "board-id") && n == 4) {
            board = rd32(b + off + 36);
            have_board = true;
        }
        n = (n + 3) & ~3u;
        if (n > size - off - 36)
            return DA_E_FORMAT;
        off += 36 + n;
    }
    /* this node's path */
    u32 myplen = plen;
    if (depth > 0) {
        char nm[48];

        put(nm, sizeof(nm), name ? name : "?", name ? name_len : 1);
        if (plen + 1 < PATH_MAX_LEN) {
            x->path[plen] = '/';
            put(x->path + plen + 1, PATH_MAX_LEN - plen - 1, nm, slen(nm));
            myplen = plen + 1 + slen(x->path + plen + 1);
        }
    }
    x->path[myplen] = 0;
    if (depth == 1) {
        if (equals(x->path, "/chosen"))
            mode = 1;
        else if (equals(x->path, "/arm-io"))
            mode = 2;
        else
            mode = 0;
    }
    if (mode == 1 && depth == 1 && have_chip) {
        x->r->chip_id = chip;
        x->have_chip = true;
    }
    if (mode == 1 && depth == 1 && have_board) {
        x->r->board_id = board;
        x->have_board = true;
    }
    if (mode == 2 && depth >= 2 && compat && compat_len > 0) {
        const struct devcomp *c;
        u32 colour, i;
        bool reg_ok = have_reg && reg_len >= 8 && (reg_len & 3) == 0;

        for (i = 0; i < compat_len && !compat[i]; i++)
            ;
        if (i < compat_len) { /* a non-empty list: something to match */
            devcomp_match(compat, compat_len, &c, &colour);
            if (c) {
                if (colour == DC_GREEN && c->needs_reg && !reg_ok)
                    colour = DC_YELLOW;
                for (u32 k = 0; k < devcomp_n && k < 64; k++)
                    if (&devcomp_table[k] == c && starts_with(x->path, c->path_prefix))
                        x->seen |= 1ull << k;
            } else {
                colour = DC_RED;
            }
            add_row(x->r, colour, c && c->needed, x->path, compat + i, compat_len - i, c ? c->name : NULL);
        }
    }
    for (u32 i = 0; i < nc; i++) {
        u32 e;
        int rc = walk(x, off, depth + 1, mode, myplen, &e);

        if (rc)
            return rc;
        off = e;
    }
    x->path[myplen] = 0;
    *end = off;
    return DA_OK;
}

const struct devtable_entry *da_closest(u32 chip_id, u32 board_id)
{
    (void)board_id;
    return devtable_find_chip(chip_id);
}

int da_analyze(const void *adt, u32 adt_size, struct da_report *out)
{
    struct ctx x;
    u32 end;
    int rc;

    if (!adt || !out)
        return DA_E_ARG;
    out->chip_id = out->board_id = 0;
    out->ids_valid = false;
    out->closest = NULL;
    out->n_green = out->n_yellow = out->n_red = out->n_rows = out->n_dropped = 0;
    out->needed_ok = false;
    out->missing = 0;
    x.base = adt;
    x.size = adt_size;
    x.r = out;
    x.seen = 0;
    x.have_chip = x.have_board = false;
    x.path[0] = 0;
    rc = walk(&x, 0, 0, 0, 0, &end);
    if (rc)
        return rc;
    out->ids_valid = x.have_chip && x.have_board;
    if (out->ids_valid)
        out->closest = da_closest(out->chip_id, out->board_id);
    out->needed_ok = true;
    for (u32 k = 0; k < devcomp_n; k++) {
        const struct devcomp *c = &devcomp_table[k];

        if (c->needed && !(k < 64 && (x.seen >> k & 1))) {
            out->needed_ok = false;
            out->missing |= 1ull << k;
            add_row(out, DC_RED, true, c->path_prefix, "", 0, c->name);
        }
    }
    return DA_OK;
}

/* ---- text ---- */
struct app {
    char *buf;
    u32 n, cap;
};

static void ap_char(struct app *a, char c)
{
    if (a->cap && a->n + 1 < a->cap)
        a->buf[a->n++] = c;
    if (a->cap)
        a->buf[a->n] = 0;
}

static void ap_str(struct app *a, const char *s)
{
    for (; *s; s++)
        ap_char(a, *s);
}

static void ap_hex(struct app *a, u64 v)
{
    char t[16];
    int n = 0;

    do {
        t[n++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v);
    ap_str(a, "0x");
    while (n)
        ap_char(a, t[--n]);
}

static void ap_dec(struct app *a, u32 v)
{
    char t[10];
    int n = 0;

    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        ap_char(a, t[--n]);
}

static void ap_ids(struct app *a, const struct da_report *r, const char *sep)
{
    if (r->ids_valid) {
        ap_hex(a, r->chip_id);
        ap_str(a, sep);
        ap_hex(a, r->board_id);
    } else {
        ap_str(a, "?");
        ap_str(a, sep);
        ap_str(a, "?");
    }
}

u32 da_format_report(const struct da_report *r, char *buf, u32 n)
{
    struct app a = {buf, 0, n};

    if (n)
        buf[0] = 0;
    ap_str(&a, "DEVICE UNKNOWN chip-id=");
    if (r->ids_valid)
        ap_hex(&a, r->chip_id);
    else
        ap_str(&a, "?");
    ap_str(&a, " board-id=");
    if (r->ids_valid)
        ap_hex(&a, r->board_id);
    else
        ap_str(&a, "?");
    ap_str(&a, "\nclosest: ");
    ap_str(&a, r->closest ? r->closest->name : "none");
    ap_str(&a, "\nknown ");
    ap_dec(&a, r->n_green);
    ap_str(&a, ", version-mismatch ");
    ap_dec(&a, r->n_yellow);
    ap_str(&a, ", no driver ");
    ap_dec(&a, r->n_red);
    ap_str(&a, " (dropped ");
    ap_dec(&a, r->n_dropped);
    ap_str(&a, ")\n");
    for (u32 pass = 0; pass < 2; pass++) /* yellow rows first, then red: the storage order is not the reading order */
        for (u32 i = 0; i < r->n_rows; i++) {
            const struct da_row *w = &r->rows[i];

            if (pass == 0 && w->colour == DC_YELLOW) {
                ap_str(&a, "Y ");
                ap_str(&a, w->path);
                ap_char(&a, ' ');
                ap_str(&a, w->component ? w->component : "?");
                ap_char(&a, ' ');
                ap_str(&a, w->compat);
                ap_char(&a, '\n');
            } else if (pass == 1 && w->colour == DC_RED) {
                ap_str(&a, "R ");
                ap_str(&a, w->path);
                ap_char(&a, ' ');
                if (w->component && !w->compat[0]) {
                    ap_str(&a, "needed:");
                    ap_str(&a, w->component);
                } else {
                    ap_str(&a, w->compat);
                }
                ap_char(&a, '\n');
            }
        }
    if (r->needed_ok) {
        ap_str(&a, "needed blocks: OK\n");
    } else {
        ap_str(&a, "needed blocks: MISSING");
        for (u32 k = 0; k < devcomp_n && k < 64; k++)
            if (r->missing >> k & 1) {
                ap_char(&a, ' ');
                ap_str(&a, devcomp_table[k].name);
            }
        ap_char(&a, '\n');
    }
    ap_str(&a, "\"known\" means a driver exists for this compatible, not that the block is powered or works\n");
    return a.n;
}

/* A bounded view of a node: offsets of its properties and children. */
static int node_skip(const u8 *b, u32 size, u32 off, int depth, u32 *end)
{
    u32 np, nc;

    if (depth > MAX_DEPTH || off > size || size - off < 8)
        return DA_E_FORMAT;
    np = rd32(b + off);
    nc = rd32(b + off + 4);
    off += 8;
    if (np > (size - off) / 36 || nc > (size - off) / 8)
        return DA_E_FORMAT;
    for (u32 i = 0; i < np; i++) {
        u32 n;

        if (size - off < 36)
            return DA_E_FORMAT;
        n = rd32(b + off + 32) & 0x7fffffffu;
        if (n > size - off - 36 || ((n + 3) & ~3u) > size - off - 36)
            return DA_E_FORMAT;
        off += 36 + ((n + 3) & ~3u);
    }
    for (u32 i = 0; i < nc; i++) {
        u32 e;
        int rc = node_skip(b, size, off, depth + 1, &e);

        if (rc)
            return rc;
        off = e;
    }
    *end = off;
    return DA_OK;
}

/* The offset of the first property of the node and its count, and of its first child; NODE name via the property. */
static int node_open(const u8 *b, u32 size, u32 off, u32 *np, u32 *nc, u32 *props, u32 *kids)
{
    u32 end;
    int rc = node_skip(b, size, off, 0, &end); /* validates the whole subtree once */

    if (rc)
        return rc;
    *np = rd32(b + off);
    *nc = rd32(b + off + 4);
    *props = off + 8;
    off += 8;
    for (u32 i = 0; i < *np; i++)
        off += 36 + (((rd32(b + off + 32) & 0x7fffffffu) + 3) & ~3u);
    *kids = off;
    return DA_OK;
}

static bool prop_is_name(const u8 *b, u32 off, const char *want)
{
    return equals_n((const char *)b + off, "name") && equals_n((const char *)b + off + 36, want);
}

/* The child of the node at off whose `name` is `want`; *child = its offset, DA_E_ARG when there is none. */
static int child_named(const u8 *b, u32 size, u32 off, const char *want, u32 *child)
{
    u32 np, nc, props, kids;
    int rc = node_open(b, size, off, &np, &nc, &props, &kids);

    if (rc)
        return rc;
    for (u32 c = 0; c < nc; c++) {
        u32 cnp, cnc, cp, ck, p = 0, e;

        rc = node_open(b, size, kids, &cnp, &cnc, &cp, &ck);
        if (rc)
            return rc;
        for (u32 i = 0; i < cnp; i++) {
            if (prop_is_name(b, cp + p, want)) {
                *child = kids;
                return DA_OK;
            }
            p += 36 + (((rd32(b + cp + p + 32) & 0x7fffffffu) + 3) & ~3u);
        }
        rc = node_skip(b, size, kids, 0, &e);
        if (rc)
            return rc;
        kids = e;
    }
    return DA_E_ARG;
}

static void ap_comment_line(struct app *a, const char *tag, const char *a1, const char *a2, const char *a3)
{
    ap_str(a, "# ");
    ap_str(a, tag);
    ap_char(a, ' ');
    ap_str(a, a1);
    if (a2) {
        ap_char(a, ' ');
        ap_str(a, a2);
    }
    if (a3 && a3[0]) {
        ap_char(a, ' ');
        ap_str(a, a3);
    }
    ap_char(a, '\n');
}

u32 da_write_draft(const struct da_report *r, const void *adt, u32 adt_size, char *buf, u32 n)
{
    struct app a = {buf, 0, n};
    const u8 *b = adt;
    u32 chosen, cmm;

    if (n)
        buf[0] = 0;
    ap_str(&a, "# DRAFT written by OpenBoot analysis mode; unverified; edit before submitting\n");
    ap_str(&a, "[device]\nname = \"unknown (");
    ap_ids(&a, r, "/");
    ap_str(&a, ")\"\nsoc = \"");
    ap_str(&a, r->closest ? r->closest->soc : "unknown");
    ap_str(&a, "\"\ntier = \"experimental\"\nchip_ids = [");
    ap_hex(&a, r->ids_valid ? r->chip_id : 0);
    ap_str(&a, "]\nboard_ids = [");
    ap_hex(&a, r->ids_valid ? r->board_id : 0);
    ap_str(&a, "]\n");
    if (!r->ids_valid)
        ap_str(&a, "# chip-id or board-id was not found in /chosen: fill in both\n");
    ap_str(&a, "\n[quirks]\nnames = []\n");
    if (r->closest)
        for (u32 i = 0; i < r->closest->n_quirks && i < DEVTABLE_MAX_QUIRKS; i++)
            ap_comment_line(&a, "try:", r->closest->quirks[i], NULL, NULL);
    for (u32 i = 0; i < r->n_rows; i++) {
        const struct da_row *w = &r->rows[i];

        if (w->colour == DC_YELLOW)
            ap_comment_line(&a, "yellow:", w->path, w->component ? w->component : "?", w->compat);
        else if (w->colour == DC_RED && w->component && !w->compat[0])
            ap_comment_line(&a, "red: needed, missing:", w->path, w->component, NULL);
        else if (w->colour == DC_RED)
            ap_comment_line(&a, "red:", w->path, w->compat, NULL);
    }
    if (r->n_dropped) {
        ap_str(&a, "# ");
        ap_dec(&a, r->n_dropped);
        ap_str(&a, " more rows were not kept in the report\n");
    }
    if (adt && child_named(b, adt_size, 0, "chosen", &chosen) == DA_OK &&
        child_named(b, adt_size, chosen, "carveout-memory-map", &cmm) == DA_OK) {
        u32 np, nc, props, kids;

        if (node_open(b, adt_size, cmm, &np, &nc, &props, &kids) == DA_OK) {
            u32 off = props;

            for (u32 i = 0; i < np; i++) {
                u32 len = rd32(b + off + 32) & 0x7fffffffu;
                const char *nm = (const char *)b + off;

                if (len == 16 && nm[0] == 'r' && nm[1] == 'e' && nm[2] == 'g' && nm[3] == 'i' && nm[4] == 'o' &&
                    nm[5] == 'n' && nm[6] == '-' && nm[7] == 'i' && nm[8] == 'd' && nm[9] == '-') {
                    u64 base = (u64)rd32(b + off + 36) | (u64)rd32(b + off + 40) << 32;
                    u64 size = (u64)rd32(b + off + 44) | (u64)rd32(b + off + 48) << 32;

                    ap_str(&a, "# carveout ");
                    for (u32 k = 0; k < 32 && nm[k]; k++)
                        ap_char(&a, nm[k]);
                    ap_str(&a, " base ");
                    ap_hex(&a, base);
                    ap_str(&a, " size ");
                    ap_hex(&a, size);
                    ap_char(&a, '\n');
                }
                off += 36 + ((len + 3) & ~3u);
            }
        }
    }
    return a.n;
}
