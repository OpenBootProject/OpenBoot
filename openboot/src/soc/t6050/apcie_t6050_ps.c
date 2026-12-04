/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The stage-1 PMGR rows and ApplePMGR's per-word rule (stream D, plan WU5-15); labels in apcie_t6050_ps.h. Pure. */
#include "apcie_t6050_ps.h"

#define APCIE_PS_BUSY_MASK   0x40000400u /* bits 30 and 10: busy / dev-disable */
#define APCIE_PS_AUTO_ENABLE BIT(28)
#define APCIE_PS_ACTUAL      GENMASK(7, 4)
#define APCIE_PS_TARGET      GENMASK(3, 0)
#define APCIE_PS_ON_LEVEL    0xf
#define APCIE_PS_WRITE_A_MSK 0xeffffcffu /* clears bit 28 and the sticky bits 9:8 [PROVEN PMGRK 0x28b68-0x28b70] */
#define APCIE_PS_WRITE_B_MSK 0xfffffcf0u /* keeps the PS_AUTO level, clears TARGET and the sticky bits */

#define APCIE_PS_MAX_COLD 6
#define APCIE_PS_MAX_AUS5 3
#define APCIE_PS_MAX_WRITE (APCIE_PS_MAX_COLD + APCIE_PS_MAX_AUS5)
#define APCIE_PS_MAX_DEPTH 32 /* the real tree is <= 5 deep; beyond this the parent graph is cyclic */

enum ps_act apcie_ps_next(u32 w, u32 *a, u32 *b)
{
    /* on, busy bits clear -> never rewrite an on domain */
    if (FIELD_GET(APCIE_PS_ACTUAL, w) == APCIE_PS_ON_LEVEL && FIELD_GET(APCIE_PS_TARGET, w) == APCIE_PS_ON_LEVEL &&
        !(w & APCIE_PS_BUSY_MASK))
        return PS_SKIP;
    if (w & APCIE_PS_AUTO_ENABLE) {
        /* R-b: auto-PM with a target other than 0xf has no PROVEN sequence */
        if (FIELD_GET(APCIE_PS_TARGET, w) != APCIE_PS_ON_LEVEL)
            return PS_STOP;
        /* R-c: WRITE A, wait ACTUAL 0xf (APCIE_PS_WAIT_US), WRITE B, wait again; no WRITE C */
        *a = w & APCIE_PS_WRITE_A_MSK;
        *b = (*a & APCIE_PS_WRITE_B_MSK) | APCIE_PS_ON_LEVEL;
        return PS_WRITE_A_B;
    }
    /* R-d: auto-PM already off -> a single WRITE B */
    *b = (w & APCIE_PS_WRITE_B_MSK) | APCIE_PS_ON_LEVEL;
    return PS_WRITE_B;
}

static const struct apcie_ps_rec *apcie_ps_find(const struct apcie_ps_rec *recs, u32 n, u16 id)
{
    for (u32 i = 0; i < n; i++)
        if (recs[i].id == id)
            return &recs[i];
    return NULL;
}

struct apcie_ps_ctx {
    const struct apcie_ps_rec *recs;
    u32 n;
    const u16 *writeset;
    u32 n_writes;
    struct apcie_ps_row *rows;
    u32 max;
    u32 n_rows;
    int err;
};

static bool apcie_ps_id_in(const u16 *set, u32 n, u16 id)
{
    for (u32 i = 0; i < n; i++)
        if (set[i] == id)
            return true;
    return false;
}

static bool apcie_ps_in_writeset(const struct apcie_ps_ctx *c, u16 id)
{
    return apcie_ps_id_in(c->writeset, c->n_writes, id);
}

static bool apcie_ps_row_seen(const struct apcie_ps_ctx *c, u16 id)
{
    for (u32 i = 0; i < c->n_rows; i++)
        if (c->rows[i].id == id)
            return true;
    return false;
}

static void apcie_ps_emit(struct apcie_ps_ctx *c, enum apcie_ps_op op, u16 id, u64 ps_addr)
{
    if (c->n_rows >= c->max) {
        c->err = -4;
        return;
    }
    c->rows[c->n_rows].op = op;
    c->rows[c->n_rows].id = id;
    c->rows[c->n_rows]._pad = 0;
    c->rows[c->n_rows].ps_addr = ps_addr;
    c->n_rows++;
}

/* Post-order over the four v2 parent slots. Write-set ids and no-PS-word records get no check row here;
 * the write rows are appended after the walk, in the plan's order. */
static void apcie_ps_walk(struct apcie_ps_ctx *c, u16 id, u32 depth)
{
    if (!id || c->err)
        return;
    if (depth > APCIE_PS_MAX_DEPTH) {
        c->err = -5;
        return;
    }
    if (apcie_ps_row_seen(c, id))
        return;
    const struct apcie_ps_rec *rec = apcie_ps_find(c->recs, c->n, id);
    if (!rec) {
        c->err = -3;
        return;
    }
    for (u32 i = 0; i < 4; i++) {
        apcie_ps_walk(c, rec->parents[i], depth + 1);
        if (c->err)
            return;
    }
    if (!apcie_ps_in_writeset(c, id) && rec->ps_addr)
        apcie_ps_emit(c, APCIE_PS_CHECK_ON, id, rec->ps_addr);
}

/* The write set, in row order: the cold indices (3, 4 only when GE is not harvested), then the AUS5
 * indices in macOS's order 15, 17, 11. A named index whose record has no PS word is
 * skipped; a named index whose gate id has no record is a refusal. */
static int apcie_ps_writeset(const struct apcie_t6050_params *p, const struct apcie_ps_rec *recs, u32 n,
                             u16 out[APCIE_PS_MAX_WRITE])
{
    static const u8 cold_idx[APCIE_PS_MAX_COLD] = { 2, 3, 4, 6, 8, 9 };
    static const u8 aus5_idx[APCIE_PS_MAX_AUS5] = { 15, 17, 11 };
    u32 nw = 0;

    for (u32 i = 0; i < APCIE_PS_MAX_COLD; i++) {
        u32 gi = cold_idx[i];
        if ((gi == 3 || gi == 4) && p->ge_present)
            continue;
        if (gi >= p->n_gates)
            continue;
        const struct apcie_ps_rec *rec = apcie_ps_find(recs, n, (u16)(p->gates[gi] & 0xffff));
        if (!rec)
            return -2;
        if (rec->ps_addr && !apcie_ps_id_in(out, nw, rec->id))
            out[nw++] = rec->id;
    }
    for (u32 i = 0; i < APCIE_PS_MAX_AUS5; i++) {
        u32 gi = aus5_idx[i];
        if (gi >= p->n_gates)
            continue;
        const struct apcie_ps_rec *rec = apcie_ps_find(recs, n, (u16)(p->gates[gi] & 0xffff));
        if (!rec)
            return -2;
        if (rec->ps_addr && !apcie_ps_id_in(out, nw, rec->id))
            out[nw++] = rec->id;
    }
    return (int)nw;
}

int apcie_t6050_ps_rows(const struct apcie_t6050_params *p, const struct apcie_ps_rec *recs, u32 n,
                        struct apcie_ps_row *rows, u32 max)
{
    if (!p || !recs || !rows)
        return -1;

    u16 writeset[APCIE_PS_MAX_WRITE];
    int n_writes = apcie_ps_writeset(p, recs, n, writeset);
    if (n_writes < 0)
        return n_writes;

    struct apcie_ps_ctx c = {
        .recs = recs,
        .n = n,
        .writeset = writeset,
        .n_writes = (u32)n_writes,
        .rows = rows,
        .max = max,
        .n_rows = 0,
        .err = 0,
    };
    for (u32 i = 0; i < p->n_gates; i++) {
        apcie_ps_walk(&c, (u16)(p->gates[i] & 0xffff), 0);
        if (c.err)
            return c.err;
    }
    for (int i = 0; i < n_writes; i++) {
        const struct apcie_ps_rec *rec = apcie_ps_find(recs, n, writeset[i]);
        apcie_ps_emit(&c, APCIE_PS_ON, writeset[i], rec->ps_addr);
        if (c.err)
            return c.err;
    }
    return (int)c.n_rows;
}
