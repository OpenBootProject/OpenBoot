// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* openboot/src/dbg/dbg_obhid_inj.c: pure obhid page writer, sink routing and touch-inject grammar (see dbg_obhid_inj.h).
 * Ring layout PROVEN by win/input/obhid/core/obhid_dbg_page.h (_Static_assert on every offset) and docs/obhid-debug.md section 3:
 * key ring ev_head 0x080 / ev_tail 0x100 / ev[256] at 0x400 (4-byte slots), touch ring tev_head 0x800 / tev_tail 0x880 /
 * tev[128] at 0xC00 (8-byte slots); indices only grow, slot = index mod size; writer order: slots, dmb, head. */
#include "dbg_obhid_inj.h"

#define PAGE_X_MAX 15380   /* PTP logical units, docs/obhid-debug.md section 3 */
#define PAGE_Y_MAX 9426

int obhid_inj_sink(u64 obhid_test, u32 host_attached, u64 vinput, bool touch)
{
    if (obhid_test != 0 && host_attached != 0)
        return OBHID_INJ_SINK_OBHID;
    if (!touch && vinput != 0)
        return OBHID_INJ_SINK_VINPUT;
    return OBHID_INJ_SINK_NONE;
}

/* ---- the writer ---- */

struct ring {
    u32 head_off, tail_off, slots_off, slot_size, size;
    u32 zero_off, zero_len;   /* the unused field of a slot, written as 0 whatever the caller passed */
};

static int put(const struct obhid_inj_mem *m, u64 page, const struct ring *g, const void *slot_src, u32 n, struct obhid_inj_res *r)
{
    u64 magic = 0, head = 0, tail = 0, used;
    u32 version = 0, room;
    u64 v;

    if (r) {
        r->head = r->tail = r->magic = 0;
        r->room = 0;
        r->version = 0;
    }
    if (!m || !m->rd || !m->wr || !m->dmb || !r || (n && !slot_src))
        return OBHID_INJ_FAULT;
    if (m->rd(m->ctx, page + offsetof(struct obhid_dbg_page, magic), &magic, sizeof magic))
        return OBHID_INJ_FAULT;
    r->magic = magic;
    if (m->rd(m->ctx, page + offsetof(struct obhid_dbg_page, version), &version, sizeof version))
        return OBHID_INJ_FAULT;
    r->version = version;
    if (m->rd(m->ctx, page + g->head_off, &head, sizeof head))
        return OBHID_INJ_FAULT;
    r->head = head;
    if (m->rd(m->ctx, page + g->tail_off, &tail, sizeof tail))
        return OBHID_INJ_FAULT;
    r->tail = tail;
    if (magic != OBHID_DBG_MAGIC)
        return OBHID_INJ_BAD_MAGIC;
    if (version != OBHID_DBG_VERSION)
        return OBHID_INJ_BAD_VERSION;
    used = head - tail;
    room = used > g->size ? 0 : g->size - (u32)used;
    r->room = room;
    if (n > room)
        return OBHID_INJ_FULL;
    for (u32 i = 0; i < n; i++) {
        const u8 *src = (const u8 *)slot_src + (u64)i * g->slot_size;
        u8 buf[8];

        for (u32 b = 0; b < g->slot_size; b++)
            buf[b] = (b >= g->zero_off && b < g->zero_off + g->zero_len) ? 0 : src[b];
        if (m->wr(m->ctx, page + g->slots_off + (head + i) % g->size * g->slot_size, buf, g->slot_size))
            return OBHID_INJ_FAULT;
    }
    if (n == 0)
        return OBHID_INJ_OK;
    m->dmb(m->ctx);
    v = head + n;
    if (m->wr(m->ctx, page + g->head_off, &v, sizeof v))
        return OBHID_INJ_FAULT;
    r->head = v;
    r->room = room - n;
    return OBHID_INJ_OK;
}

int obhid_inj_put_keys(const struct obhid_inj_mem *m, u64 page, const struct obhid_dbg_ev *ev, u32 n, struct obhid_inj_res *r)
{
    static const struct ring g = {offsetof(struct obhid_dbg_page, ev_head), offsetof(struct obhid_dbg_page, ev_tail),
                                  offsetof(struct obhid_dbg_page, ev), sizeof(struct obhid_dbg_ev), OBHID_DBG_SLOTS,
                                  offsetof(struct obhid_dbg_ev, zero), sizeof(((struct obhid_dbg_ev *)0)->zero)};

    return put(m, page, &g, ev, n, r);
}

int obhid_inj_put_touch(const struct obhid_inj_mem *m, u64 page, const struct obhid_dbg_tev *op, u32 n, struct obhid_inj_res *r)
{
    static const struct ring g = {offsetof(struct obhid_dbg_page, tev_head), offsetof(struct obhid_dbg_page, tev_tail),
                                  offsetof(struct obhid_dbg_page, tev), sizeof(struct obhid_dbg_tev), OBHID_DBG_TSLOTS,
                                  offsetof(struct obhid_dbg_tev, zero), sizeof(((struct obhid_dbg_tev *)0)->zero)};

    return put(m, page, &g, op, n, r);
}

/* ---- the touch grammar ---- */

struct emit {
    struct obhid_dbg_tev *ops;
    u32 cap, n;
    bool over;
};

static void emit(struct emit *e, u8 op, u8 slot, s64 x, s64 y, u8 flags)
{
    if (e->n >= e->cap) {
        e->over = true;
        return;
    }
    e->ops[e->n].op = op;
    e->ops[e->n].slot = slot;
    e->ops[e->n].x = (u16)x;
    e->ops[e->n].y = (u16)y;
    e->ops[e->n].flags = flags;
    e->ops[e->n].zero = 0;
    e->n++;
}

static bool streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* Decimal, 1..9 digits, no sign unless allow_neg ('-' only, no '+'); false on anything else. */
static bool parse(const char *s, bool allow_neg, s64 *out)
{
    bool neg = false;
    u32 digits = 0;
    s64 v = 0;

    if (!s)
        return false;
    if (allow_neg && *s == '-') {
        neg = true;
        s++;
    }
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || ++digits > 9)
            return false;
        v = v * 10 + (*s - '0');
    }
    if (!digits)
        return false;
    *out = neg ? -v : v;
    return true;
}

static bool in_range(s64 x, s64 y)
{
    return x >= 0 && x <= PAGE_X_MAX && y >= 0 && y <= PAGE_Y_MAX;
}

/* point k of steps on the way from a to b: a + (b - a) * k / steps, signed 64-bit, truncating toward zero */
static s64 lerp(s64 a, s64 b, s64 k, s64 steps)
{
    return a + (b - a) * k / steps;
}

static bool parse_steps(int argc, char *const *argv, int idx, s64 *steps)
{
    *steps = OBHID_INJ_STEPS_DEFAULT;
    if (argc <= idx)
        return true;
    return parse(argv[idx], false, steps) && *steps >= 1 && *steps <= OBHID_INJ_STEPS_MAX;
}

int obhid_inj_touch_ops(int argc, char *const *argv, struct obhid_dbg_tev *ops, u32 cap)
{
    struct emit e = {ops, cap, 0, false};
    s64 v[4], steps;

    if (argc < 1 || !argv || !argv[0] || !ops)
        return -1;
    if (streq(argv[0], "tap") || streq(argv[0], "click")) {
        bool click = argv[0][1] == 'l';   /* "click" vs "tap" after the exact match above */

        if (argc != 3 || !parse(argv[1], false, &v[0]) || !parse(argv[2], false, &v[1]) || !in_range(v[0], v[1]))
            return -1;
        emit(&e, OBHID_TEV_MOVE, 0, v[0], v[1], 0);
        emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
        if (click) {
            emit(&e, OBHID_TEV_BUTTON, 0, 0, 0, 1);
            emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
            emit(&e, OBHID_TEV_BUTTON, 0, 0, 0, 0);
            emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
        }
        emit(&e, OBHID_TEV_UP, 0, 0, 0, 0);
        emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
    } else if (streq(argv[0], "move")) {
        if (argc != 5 && argc != 6)
            return -1;
        for (int i = 0; i < 4; i++)
            if (!parse(argv[1 + i], false, &v[i]))
                return -1;
        if (!in_range(v[0], v[1]) || !in_range(v[2], v[3]) || !parse_steps(argc, argv, 5, &steps))
            return -1;
        emit(&e, OBHID_TEV_MOVE, 0, v[0], v[1], 0);
        emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
        for (s64 k = 1; k <= steps; k++) {
            s64 x = lerp(v[0], v[2], k, steps), y = lerp(v[1], v[3], k, steps);

            if (!in_range(x, y))
                return -1;
            emit(&e, OBHID_TEV_MOVE, 0, x, y, 0);
            emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
        }
        emit(&e, OBHID_TEV_UP, 0, 0, 0, 0);
        emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
    } else if (streq(argv[0], "scroll")) {
        s64 xl, xr;

        if (argc != 4 && argc != 5)
            return -1;
        if (!parse(argv[1], false, &v[0]) || !parse(argv[2], false, &v[1]) || !parse(argv[3], true, &v[2]))
            return -1;
        xl = v[0] - OBHID_INJ_SCROLL_HALF;
        xr = v[0] + OBHID_INJ_SCROLL_HALF;
        if (!in_range(xl, v[1]) || !in_range(xr, v[1]) || !in_range(xl, v[1] + v[2]) || !parse_steps(argc, argv, 4, &steps))
            return -1;
        emit(&e, OBHID_TEV_MOVE, 0, xl, v[1], 0);
        emit(&e, OBHID_TEV_MOVE, 1, xr, v[1], 0);
        emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
        for (s64 k = 1; k <= steps; k++) {
            s64 y = lerp(v[1], v[1] + v[2], k, steps);

            if (!in_range(xl, y))
                return -1;
            emit(&e, OBHID_TEV_MOVE, 0, xl, y, 0);
            emit(&e, OBHID_TEV_MOVE, 1, xr, y, 0);
            emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
        }
        emit(&e, OBHID_TEV_UP, 0, 0, 0, 0);
        emit(&e, OBHID_TEV_UP, 1, 0, 0, 0);
        emit(&e, OBHID_TEV_FRAME, 0, 0, 0, 0);
    } else {
        return -1;
    }
    return e.over ? -1 : (int)e.n;
}
