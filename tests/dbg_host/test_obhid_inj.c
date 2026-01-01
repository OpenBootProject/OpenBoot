// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host test of openboot/src/dbg/dbg_obhid_inj.c: the pure writer of the obhid debug page (docs/obhid-debug.md section 3, version 2),
 * the sink routing and the touch-inject grammar (design D§6.6). The "memory" is a 4096-byte page at a fake address; every read and
 * write is bounds-checked, writes can be made to fault, and writes and dmb calls are logged in order. */
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_obhid_inj.h"

#define PAGE 0x80000000ULL

struct fake {
    union { struct obhid_dbg_page p; u8 raw[4096]; } m;
    int fault_write_k;      /* 1-based index of the write that fails, 0 = none */
    int fault_read_k;       /* 1-based index of the read that fails, 0 = none */
    int nwrites, nreads, ndmb;
    struct { int kind; u64 addr; u32 len; } log[512];   /* kind 0 = write, 1 = dmb */
    int nlog;
};

static int f_rd(void *ctx, u64 addr, void *dst, u32 len)
{
    struct fake *f = ctx;

    f->nreads++;
    if (f->fault_read_k && f->nreads == f->fault_read_k)
        return -1;
    if (addr < PAGE || addr - PAGE + len > sizeof f->m.raw)
        return -1;
    memcpy(dst, f->m.raw + (addr - PAGE), len);
    return 0;
}

static int f_wr(void *ctx, u64 addr, const void *src, u32 len)
{
    struct fake *f = ctx;

    f->nwrites++;
    if (f->fault_write_k && f->nwrites == f->fault_write_k)
        return -1;
    if (addr < PAGE || addr - PAGE + len > sizeof f->m.raw)
        return -1;
    memcpy(f->m.raw + (addr - PAGE), src, len);
    if (f->nlog < 512) {
        f->log[f->nlog].kind = 0;
        f->log[f->nlog].addr = addr;
        f->log[f->nlog].len = len;
        f->nlog++;
    }
    return 0;
}

static void f_dmb(void *ctx)
{
    struct fake *f = ctx;

    f->ndmb++;
    if (f->nlog < 512) {
        f->log[f->nlog].kind = 1;
        f->log[f->nlog].addr = 0;
        f->log[f->nlog].len = 0;
        f->nlog++;
    }
}

static struct fake g_fake;
static const struct obhid_inj_mem g_mem = {.ctx = &g_fake, .rd = f_rd, .wr = f_wr, .dmb = f_dmb};

static struct obhid_dbg_page *fresh(void)
{
    memset(&g_fake, 0, sizeof g_fake);
    g_fake.m.p.magic = OBHID_DBG_MAGIC;
    g_fake.m.p.version = OBHID_DBG_VERSION;
    g_fake.m.p.slots = OBHID_DBG_SLOTS;
    g_fake.m.p.tslots = OBHID_DBG_TSLOTS;
    return &g_fake.m.p;
}

/* ---- grammar ---- */

static int ops_of(struct obhid_dbg_tev *ops, u32 cap, int argc, ...)
{
    char *argv[8];
    __builtin_va_list ap;

    __builtin_va_start(ap, argc);
    for (int i = 0; i < argc; i++)
        argv[i] = __builtin_va_arg(ap, char *);
    __builtin_va_end(ap);
    memset(ops, 0xAA, cap * sizeof *ops);
    return obhid_inj_touch_ops(argc, argv, ops, cap);
}

static void chk_op(const struct obhid_dbg_tev *o, u8 op, u8 slot, u16 x, u16 y, u8 flags)
{
    CHECK_EQ(o->op, op);
    CHECK_EQ(o->slot, slot);
    CHECK_EQ(o->x, x);
    CHECK_EQ(o->y, y);
    CHECK_EQ(o->flags, flags);
    CHECK_EQ(o->zero, 0);
}

TEST(inj_touch_tap_ops) {
    struct obhid_dbg_tev o[8];

    CHECK_EQ(ops_of(o, 8, 3, "tap", "4000", "5000"), 4);
    chk_op(&o[0], OBHID_TEV_MOVE, 0, 4000, 5000, 0);
    chk_op(&o[1], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[2], OBHID_TEV_UP, 0, 0, 0, 0);
    chk_op(&o[3], OBHID_TEV_FRAME, 0, 0, 0, 0);
    /* the corners of the legal range */
    CHECK_EQ(ops_of(o, 4, 3, "tap", "0", "0"), 4);
    CHECK_EQ(ops_of(o, 4, 3, "tap", "15380", "9426"), 4);
    chk_op(&o[0], OBHID_TEV_MOVE, 0, 15380, 9426, 0);
}

TEST(inj_touch_click_ops) {
    struct obhid_dbg_tev o[8];

    CHECK_EQ(ops_of(o, 8, 3, "click", "100", "200"), 8);
    chk_op(&o[0], OBHID_TEV_MOVE, 0, 100, 200, 0);
    chk_op(&o[1], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[2], OBHID_TEV_BUTTON, 0, 0, 0, 1);
    chk_op(&o[3], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[4], OBHID_TEV_BUTTON, 0, 0, 0, 0);
    chk_op(&o[5], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[6], OBHID_TEV_UP, 0, 0, 0, 0);
    chk_op(&o[7], OBHID_TEV_FRAME, 0, 0, 0, 0);
}

TEST(inj_touch_move_interp) {
    struct obhid_dbg_tev o[40];

    CHECK_EQ(ops_of(o, 40, 5, "move", "4000", "4000", "9000", "6000"), 20);   /* default 8 steps: 2 + 16 + 2 */
    chk_op(&o[0], OBHID_TEV_MOVE, 0, 4000, 4000, 0);
    chk_op(&o[1], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[2], OBHID_TEV_MOVE, 0, 4625, 4250, 0);   /* k = 1: 4000 + 5000/8, 4000 + 2000/8 */
    chk_op(&o[3], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[16], OBHID_TEV_MOVE, 0, 9000, 6000, 0);  /* k = 8 is exactly the end point */
    chk_op(&o[17], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[18], OBHID_TEV_UP, 0, 0, 0, 0);
    chk_op(&o[19], OBHID_TEV_FRAME, 0, 0, 0, 0);
    /* descending: signed C division truncates toward zero: 9000 + (-5000)*1/3 = 9000 - 1666 */
    CHECK_EQ(ops_of(o, 40, 6, "move", "9000", "6000", "4000", "4000", "3"), 2 + 6 + 2);
    chk_op(&o[2], OBHID_TEV_MOVE, 0, 7334, 5334, 0);   /* 6000 + (-2000)/3 = 6000 - 666 */
    chk_op(&o[6], OBHID_TEV_MOVE, 0, 4000, 4000, 0);
    /* one step: start, end */
    CHECK_EQ(ops_of(o, 40, 6, "move", "1", "2", "3", "4", "1"), 6);
    chk_op(&o[2], OBHID_TEV_MOVE, 0, 3, 4, 0);
    /* a zero-length move is legal */
    CHECK_EQ(ops_of(o, 40, 5, "move", "5", "5", "5", "5"), 20);
}

TEST(inj_touch_scroll_ops) {
    struct obhid_dbg_tev o[102];

    CHECK_EQ(ops_of(o, 102, 5, "scroll", "8000", "4000", "-800", "4"), 3 * 4 + 6);
    chk_op(&o[0], OBHID_TEV_MOVE, 0, 7700, 4000, 0);
    chk_op(&o[1], OBHID_TEV_MOVE, 1, 8300, 4000, 0);
    chk_op(&o[2], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[3], OBHID_TEV_MOVE, 0, 7700, 3800, 0);   /* k = 1: 4000 - 800/4 */
    chk_op(&o[4], OBHID_TEV_MOVE, 1, 8300, 3800, 0);
    chk_op(&o[5], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[12], OBHID_TEV_MOVE, 0, 7700, 3200, 0);  /* k = 4 */
    chk_op(&o[13], OBHID_TEV_MOVE, 1, 8300, 3200, 0);
    chk_op(&o[14], OBHID_TEV_FRAME, 0, 0, 0, 0);
    chk_op(&o[15], OBHID_TEV_UP, 0, 0, 0, 0);
    chk_op(&o[16], OBHID_TEV_UP, 1, 0, 0, 0);
    chk_op(&o[17], OBHID_TEV_FRAME, 0, 0, 0, 0);
    /* default steps = 8: 3 * 8 + 6 */
    CHECK_EQ(ops_of(o, 102, 4, "scroll", "8000", "4000", "100"), 30);
    /* the legal edges: X - 300 == 0 and X + 300 == 15380 */
    CHECK_EQ(ops_of(o, 102, 4, "scroll", "300", "0", "9426"), 30);
    CHECK_EQ(ops_of(o, 102, 4, "scroll", "15080", "9426", "-9426"), 30);
}

TEST(inj_touch_scroll_max) {
    struct obhid_dbg_tev o[128];

    CHECK_EQ(OBHID_INJ_STEPS_MAX, 32);
    CHECK_EQ(ops_of(o, 128, 5, "scroll", "8000", "4000", "-800", "32"), 102);
    CHECK_EQ(ops_of(o, 102, 5, "scroll", "8000", "4000", "-800", "32"), 102);
    CHECK_EQ(ops_of(o, 101, 5, "scroll", "8000", "4000", "-800", "32"), -1);
    /* the largest of the other verbs is far below the 128-slot ring */
    CHECK_EQ(ops_of(o, 128, 6, "move", "0", "0", "15380", "9426", "32"), 2 * 32 + 4);
}

TEST(inj_touch_bad_args) {
    struct obhid_dbg_tev o[128];

    CHECK_EQ(ops_of(o, 128, 3, "tap", "15381", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "tap", "100", "9427"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "click", "15381", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 5, "move", "100", "100", "15381", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 5, "move", "100", "100", "100", "9427"), -1);
    CHECK_EQ(ops_of(o, 128, 5, "move", "15381", "100", "100", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 4, "scroll", "200", "100", "10"), -1);          /* X - 300 < 0 */
    CHECK_EQ(ops_of(o, 128, 4, "scroll", "15081", "100", "10"), -1);        /* X + 300 > 15380 */
    CHECK_EQ(ops_of(o, 128, 4, "scroll", "8000", "100", "-101"), -1);       /* leaves 0..9426 below */
    CHECK_EQ(ops_of(o, 128, 4, "scroll", "8000", "9400", "27"), -1);        /* leaves 0..9426 above */
    CHECK_EQ(ops_of(o, 128, 4, "scroll", "8000", "9427", "0"), -1);
    CHECK_EQ(ops_of(o, 128, 6, "move", "1", "1", "2", "2", "0"), -1);       /* steps 0 */
    CHECK_EQ(ops_of(o, 128, 6, "move", "1", "1", "2", "2", "33"), -1);      /* steps 33 */
    CHECK_EQ(ops_of(o, 128, 5, "scroll", "8000", "4000", "10", "0"), -1);
    CHECK_EQ(ops_of(o, 128, 5, "scroll", "8000", "4000", "10", "33"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "tap", "12a", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "tap", "", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "tap", "1 2", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "tap", "0x10", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "tap", "+5", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "tap", "-5", "100"), -1);                    /* only dY may carry a minus */
    CHECK_EQ(ops_of(o, 128, 3, "tap", "100", "-5"), -1);
    CHECK_EQ(ops_of(o, 128, 5, "scroll", "8000", "4000", "-", "4"), -1);
    CHECK_EQ(ops_of(o, 128, 5, "scroll", "8000", "4000", "--5", "4"), -1);
    CHECK_EQ(ops_of(o, 128, 5, "scroll", "8000", "4000", "10", "-4"), -1);  /* steps never negative */
    CHECK_EQ(ops_of(o, 128, 3, "tap", "99999999999999999999", "100"), -1);  /* overflow */
    CHECK_EQ(ops_of(o, 128, 4, "scroll", "8000", "4000", "99999999999999999999"), -1);
    CHECK_EQ(ops_of(o, 128, 4, "scroll", "8000", "4000", "-99999999999999999999"), -1);
    CHECK_EQ(ops_of(o, 128, 4, "tap", "100", "100", "1"), -1);              /* extra word */
    CHECK_EQ(ops_of(o, 128, 4, "click", "100", "100", "1"), -1);
    CHECK_EQ(ops_of(o, 128, 6, "move", "1", "1", "2", "2", "3"), 2 + 6 + 2); /* sanity: this one is fine */
    CHECK_EQ(ops_of(o, 128, 7, "move", "1", "1", "2", "2", "3", "4"), -1);
    CHECK_EQ(ops_of(o, 128, 6, "scroll", "8000", "4000", "10", "3", "4"), -1);
    CHECK_EQ(ops_of(o, 128, 2, "tap", "100"), -1);                          /* missing word */
    CHECK_EQ(ops_of(o, 128, 4, "move", "1", "1", "2"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "scroll", "8000", "4000"), -1);
    CHECK_EQ(ops_of(o, 128, 1, "tap"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "TAP", "100", "100"), -1);                   /* verbs are exact, lower case */
    CHECK_EQ(ops_of(o, 128, 3, "taps", "100", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "ta", "100", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "swipe", "100", "100"), -1);
    CHECK_EQ(ops_of(o, 128, 3, "", "100", "100"), -1);
    CHECK_EQ(ops_of(o, 4, 0), -1);                                         /* argc 0 */
    CHECK_EQ(ops_of(o, 3, 3, "tap", "100", "100"), -1);                     /* cap 3 for tap */
    CHECK_EQ(ops_of(o, 7, 3, "click", "100", "100"), -1);
    CHECK_EQ(obhid_inj_touch_ops(3, NULL, o, 8), -1);
    char *argv[3] = {"tap", "1", "2"};
    CHECK_EQ(obhid_inj_touch_ops(3, argv, NULL, 8), -1);
    CHECK_EQ(obhid_inj_touch_ops(-1, argv, o, 8), -1);
    char *argv2[3] = {"tap", NULL, "2"};
    CHECK_EQ(obhid_inj_touch_ops(3, argv2, o, 8), -1);
}

/* ---- writer ---- */

TEST(inj_put_touch_order) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev op[4];
    struct obhid_inj_res r;

    memset(op, 0, sizeof op);
    op[0] = (struct obhid_dbg_tev){.op = OBHID_TEV_MOVE, .slot = 0, .x = 4000, .y = 5000};
    op[1] = (struct obhid_dbg_tev){.op = OBHID_TEV_FRAME};
    op[2] = (struct obhid_dbg_tev){.op = OBHID_TEV_UP, .slot = 0};
    op[3] = (struct obhid_dbg_tev){.op = OBHID_TEV_FRAME};
    memset(&r, 0xAA, sizeof r);
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 4, &r), OBHID_INJ_OK);
    CHECK_EQ(p->tev_head, 4);
    CHECK_EQ(p->tev_tail, 0);
    CHECK_MEM(&p->tev[0], &op[0], 8);
    CHECK_MEM(&p->tev[3], &op[3], 8);
    CHECK_EQ(r.head, 4);
    CHECK_EQ(r.tail, 0);
    CHECK_EQ(r.magic, OBHID_DBG_MAGIC);
    CHECK_EQ(r.version, 2);
    CHECK_EQ(r.room, 124);
    /* four slot writes at 0xC00 + 8 * (i mod 128), then one dmb, then the head write; nothing else */
    CHECK_EQ(g_fake.nwrites, 5);
    CHECK_EQ(g_fake.ndmb, 1);
    CHECK_EQ(g_fake.nlog, 6);
    for (int i = 0; i < 4; i++) {
        CHECK_EQ(g_fake.log[i].kind, 0);
        CHECK_EQ(g_fake.log[i].addr, PAGE + 0xC00 + 8 * i);
        CHECK_EQ(g_fake.log[i].len, 8);
    }
    CHECK_EQ(g_fake.log[4].kind, 1);
    CHECK_EQ(g_fake.log[5].kind, 0);
    CHECK_EQ(g_fake.log[5].addr, PAGE + 0x800);
    CHECK_EQ(g_fake.log[5].len, 8);
    /* a second batch continues from the head */
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 2, &r), OBHID_INJ_OK);
    CHECK_EQ(p->tev_head, 6);
    CHECK_MEM(&p->tev[4], &op[0], 8);
    CHECK_EQ(r.head, 6);
    CHECK_EQ(r.room, 122);
}

TEST(inj_put_touch_zeroes_pad) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev op = {.op = OBHID_TEV_BUTTON, .slot = 0, .flags = 1, .zero = 0x55};
    struct obhid_inj_res r;

    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, &op, 1, &r), OBHID_INJ_OK);
    CHECK_EQ(p->tev[0].op, OBHID_TEV_BUTTON);
    CHECK_EQ(p->tev[0].flags, 1);
    CHECK_EQ(p->tev[0].zero, 0);   /* unused fields go out zero (C9 ruling) */
}

TEST(inj_put_touch_wrap) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev op[4];
    struct obhid_inj_res r;

    for (int i = 0; i < 4; i++)
        op[i] = (struct obhid_dbg_tev){.op = OBHID_TEV_MOVE, .slot = i, .x = 100 + i, .y = 200 + i};
    p->tev_head = 126;
    p->tev_tail = 126;
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 4, &r), OBHID_INJ_OK);
    CHECK_EQ(p->tev_head, 130);
    CHECK_MEM(&p->tev[126], &op[0], 8);
    CHECK_MEM(&p->tev[127], &op[1], 8);
    CHECK_MEM(&p->tev[0], &op[2], 8);
    CHECK_MEM(&p->tev[1], &op[3], 8);
    /* a head far past 2^32 still lands on index mod 128 */
    memset(&p->tev, 0, sizeof p->tev);
    p->tev_head = 0x100000000ULL + 127;
    p->tev_tail = 0x100000000ULL + 127;
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 2, &r), OBHID_INJ_OK);
    CHECK_EQ(p->tev_head, 0x100000000ULL + 129);
    CHECK_MEM(&p->tev[127], &op[0], 8);
    CHECK_MEM(&p->tev[0], &op[1], 8);
}

TEST(inj_put_touch_full) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev op[4];
    struct obhid_inj_res r;

    memset(op, 0, sizeof op);
    p->tev_head = 126;
    p->tev_tail = 0;
    memset(&r, 0, sizeof r);
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 4, &r), OBHID_INJ_FULL);
    CHECK_EQ(r.room, 2);
    CHECK_EQ(r.head, 126);
    CHECK_EQ(r.tail, 0);
    CHECK_EQ(g_fake.nwrites, 0);
    CHECK_EQ(g_fake.ndmb, 0);
    CHECK_EQ(p->tev_head, 126);
    /* exactly room is fine, and then the ring is full */
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 2, &r), OBHID_INJ_OK);
    CHECK_EQ(p->tev_head, 128);
    CHECK_EQ(r.room, 0);
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 1, &r), OBHID_INJ_FULL);
    CHECK_EQ(r.room, 0);
    /* a tail ahead of the head (corrupt page) is room 0, not a huge room */
    p->tev_head = 10;
    p->tev_tail = 20;
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 1, &r), OBHID_INJ_FULL);
    CHECK_EQ(r.room, 0);
    /* a gap above the ring size likewise */
    p->tev_head = 500;
    p->tev_tail = 0;
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 1, &r), OBHID_INJ_FULL);
    CHECK_EQ(r.room, 0);
    /* one past the ring size (corrupt page) is room 0, not a wrapped-around huge room */
    p->tev_head = 129;
    p->tev_tail = 0;
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 1, &r), OBHID_INJ_FULL);
    CHECK_EQ(r.room, 0);
    /* more ops than the whole ring */
    p->tev_head = 0;
    p->tev_tail = 0;
    struct obhid_dbg_tev big[129];
    memset(big, 0, sizeof big);
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, big, 129, &r), OBHID_INJ_FULL);
    CHECK_EQ(r.room, 128);
}

TEST(inj_put_bad_magic) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev op = {.op = OBHID_TEV_FRAME};
    struct obhid_dbg_ev ev = {.usage = 0x04, .down = 1};
    struct obhid_inj_res r;

    p->magic ^= 1;
    memset(&r, 0, sizeof r);
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, &op, 1, &r), OBHID_INJ_BAD_MAGIC);
    CHECK_EQ(r.magic, OBHID_DBG_MAGIC ^ 1);
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, &ev, 1, &r), OBHID_INJ_BAD_MAGIC);
    CHECK_EQ(g_fake.nwrites, 0);
    CHECK_EQ(g_fake.ndmb, 0);
    p->magic = 0;
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, &ev, 1, &r), OBHID_INJ_BAD_MAGIC);
    CHECK_EQ(g_fake.nwrites, 0);
}

TEST(inj_put_bad_version) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev op = {.op = OBHID_TEV_FRAME};
    struct obhid_dbg_ev ev = {.usage = 0x04, .down = 1};
    struct obhid_inj_res r;

    p->version = 1;
    memset(&r, 0, sizeof r);
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, &op, 1, &r), OBHID_INJ_BAD_VERSION);
    CHECK_EQ(r.version, 1);
    memset(&r, 0, sizeof r);
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, &ev, 1, &r), OBHID_INJ_BAD_VERSION);
    CHECK_EQ(r.version, 1);
    CHECK_EQ(g_fake.nwrites, 0);
    p->version = 3;
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, &ev, 1, &r), OBHID_INJ_BAD_VERSION);
    CHECK_EQ(r.version, 3);
    CHECK_EQ(g_fake.nwrites, 0);
    /* magic is checked before the version */
    p->magic = 7;
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, &ev, 1, &r), OBHID_INJ_BAD_MAGIC);
}

TEST(inj_put_fault_keeps_head) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev op[6];
    struct obhid_inj_res r;

    memset(op, 0, sizeof op);
    for (int i = 0; i < 6; i++)
        op[i].op = OBHID_TEV_FRAME;
    p->tev_head = 5;
    p->tev_tail = 5;
    g_fake.fault_write_k = 3;   /* the third slot write */
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 6, &r), OBHID_INJ_FAULT);
    CHECK_EQ(p->tev_head, 5);
    CHECK_EQ(g_fake.ndmb, 0);   /* no publish step after a fault */
    CHECK_EQ(g_fake.nwrites, 3);
    /* a fault on the head write itself: slots are written but the head is not advanced */
    fresh();
    g_fake.fault_write_k = 7;
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 6, &r), OBHID_INJ_FAULT);
    CHECK_EQ(g_fake.m.p.tev_head, 0);
    CHECK_EQ(g_fake.ndmb, 1);
    /* faults on each of the four header reads and on the tail */
    for (int k = 1; k <= 4; k++) {
        fresh();
        g_fake.fault_read_k = k;
        CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, op, 1, &r), OBHID_INJ_FAULT);
        CHECK_EQ(g_fake.nwrites, 0);
    }
    /* an unreadable page address */
    fresh();
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE + 0x10000, op, 1, &r), OBHID_INJ_FAULT);
    CHECK_EQ(g_fake.nwrites, 0);
}

TEST(inj_put_keys_wrap) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_ev ev[6];
    struct obhid_inj_res r;

    for (int i = 0; i < 6; i++)
        ev[i] = (struct obhid_dbg_ev){.usage = 0x04 + i, .down = i & 1, .zero = 0x1234};
    p->ev_head = 254;
    p->ev_tail = 250;
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, ev, 6, &r), OBHID_INJ_OK);
    CHECK_EQ(p->ev_head, 260);
    CHECK_EQ(r.head, 260);
    CHECK_EQ(r.tail, 250);
    CHECK_EQ(r.room, 256 - 4 - 6);
    CHECK_EQ(p->ev[254].usage, 0x04);
    CHECK_EQ(p->ev[255].usage, 0x05);
    CHECK_EQ(p->ev[255].down, 1);
    CHECK_EQ(p->ev[0].usage, 0x06);
    CHECK_EQ(p->ev[3].usage, 0x09);
    CHECK_EQ(p->ev[3].down, 1);
    CHECK_EQ(p->ev[0].zero, 0);
    /* the key ring is a different ring: touch ring untouched */
    CHECK_EQ(p->tev_head, 0);
    /* order: slots (offset 0x400, 4 bytes each), one dmb, then the head at 0x080 */
    CHECK_EQ(g_fake.nwrites, 7);
    CHECK_EQ(g_fake.log[0].addr, PAGE + 0x400 + 4 * 254);
    CHECK_EQ(g_fake.log[0].len, 4);
    CHECK_EQ(g_fake.log[1].addr, PAGE + 0x400 + 4 * 255);
    CHECK_EQ(g_fake.log[2].addr, PAGE + 0x400);
    CHECK_EQ(g_fake.log[6].kind, 1);
    CHECK_EQ(g_fake.log[7].kind, 0);
    CHECK_EQ(g_fake.log[7].addr, PAGE + 0x080);
    CHECK_EQ(g_fake.log[7].len, 8);
}

TEST(inj_put_keys_full) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_ev ev[4] = {{0x04, 1, 0}, {0x04, 0, 0}, {0x05, 1, 0}, {0x05, 0, 0}};
    struct obhid_inj_res r;

    p->ev_head = 254;
    p->ev_tail = 0;
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, ev, 4, &r), OBHID_INJ_FULL);
    CHECK_EQ(r.room, 2);
    CHECK_EQ(r.head, 254);
    CHECK_EQ(r.tail, 0);
    CHECK_EQ(g_fake.nwrites, 0);
    CHECK_EQ(p->ev_head, 254);
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, ev, 2, &r), OBHID_INJ_OK);
    CHECK_EQ(p->ev_head, 256);
    CHECK_EQ(r.room, 0);
}

TEST(inj_put_args) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_ev ev = {.usage = 4, .down = 1};
    struct obhid_inj_res r;
    struct obhid_inj_mem nomem = {0};

    /* NULL op array with n > 0 is a fault, nothing written */
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, NULL, 1, &r), OBHID_INJ_FAULT);
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, NULL, 1, &r), OBHID_INJ_FAULT);
    CHECK_EQ(obhid_inj_put_keys(&nomem, PAGE, &ev, 1, &r), OBHID_INJ_FAULT);
    CHECK_EQ(g_fake.nwrites, 0);
    /* n == 0 writes nothing and reports the room (no head change) */
    CHECK_EQ(obhid_inj_put_keys(&g_mem, PAGE, &ev, 0, &r), OBHID_INJ_OK);
    CHECK_EQ(r.room, 256);
    CHECK_EQ(g_fake.nwrites, 0);
    CHECK_EQ(p->ev_head, 0);
}

TEST(inj_sink_table) {
    const u64 page = 0x80000000ULL, vin = 0x1234;

    CHECK_EQ(obhid_inj_sink(page, 1, vin, false), OBHID_INJ_SINK_OBHID);
    CHECK_EQ(obhid_inj_sink(0, 1, vin, false), OBHID_INJ_SINK_VINPUT);
    CHECK_EQ(obhid_inj_sink(page, 0, vin, false), OBHID_INJ_SINK_VINPUT);   /* no host attached: the obhid page is not used */
    CHECK_EQ(obhid_inj_sink(page, 0, 0, false), OBHID_INJ_SINK_NONE);
    CHECK_EQ(obhid_inj_sink(0, 0, 0, false), OBHID_INJ_SINK_NONE);
    CHECK_EQ(obhid_inj_sink(0, 1, 0, false), OBHID_INJ_SINK_NONE);
    CHECK_EQ(obhid_inj_sink(page, 1, 0, false), OBHID_INJ_SINK_OBHID);
    CHECK_EQ(obhid_inj_sink(page, 2, 0, false), OBHID_INJ_SINK_OBHID);      /* host_attached is a flag: non-zero counts */
    CHECK_EQ(obhid_inj_sink(page, 1, vin, true), OBHID_INJ_SINK_OBHID);
    CHECK_EQ(obhid_inj_sink(0, 1, vin, true), OBHID_INJ_SINK_NONE);         /* touch never goes to vinput */
    CHECK_EQ(obhid_inj_sink(page, 0, vin, true), OBHID_INJ_SINK_NONE);
    CHECK_EQ(obhid_inj_sink(0, 0, 0, true), OBHID_INJ_SINK_NONE);
    CHECK_EQ(OBHID_INJ_SINK_NONE, 0);
}

/* the writer and the grammar compose: grammar output goes through the writer as one all-or-nothing batch */
TEST(inj_grammar_into_page) {
    struct obhid_dbg_page *p = fresh();
    struct obhid_dbg_tev ops[128];
    struct obhid_inj_res r;
    char *argv[4] = {"scroll", "8000", "4000", "-800"};
    int n = obhid_inj_touch_ops(4, argv, ops, 128);

    CHECK_EQ(n, 30);
    CHECK_EQ(obhid_inj_put_touch(&g_mem, PAGE, ops, (u32)n, &r), OBHID_INJ_OK);
    CHECK_EQ(p->tev_head, 30);
    CHECK_MEM(p->tev, ops, 30 * 8);
    CHECK_EQ(r.room, 128 - 30);
}
