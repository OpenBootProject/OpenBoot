// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dcpx_svc_core.c: the pure core of the OB_DCPX service: x1 decode, PROBE / STATUS answers, the tick scheduler, the W1 port-call
 * answers, the hide plan builder (R-D2, R-D4) and the MAP guest-RAM check (R-D6). Fake DART trees stand in for iBoot's tables. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "dcpx/dcpx_svc_core.h"
#include "dcp_zc_dart.h"
#include "dcpx/dcpx_leaf.h"

/* ---- 1. x1 decode ---- */

TEST(decode_splits_op_and_display)
{
    struct dcpx_req r;

    CHECK_EQ(dcpx_svc_decode(3, &r), DCPX_ROUTE_FLIP);
    CHECK_EQ(r.op, 3);
    CHECK_EQ(r.display, 0);
    CHECK_EQ(dcpx_svc_decode(0, &r), DCPX_ROUTE_FLIP);
    CHECK_EQ(dcpx_svc_decode(0xffff, &r), DCPX_ROUTE_FLIP); /* the op range is the flip core's to judge */
    CHECK_EQ(r.op, 0xffff);
    CHECK_EQ(dcpx_svc_decode((1ull << 16) | 4, &r), DCPX_ROUTE_EXT);
    CHECK_EQ(r.op, 4);
    CHECK_EQ(r.display, 1);
    CHECK_EQ(r.sess, 0);
    CHECK_EQ(dcpx_svc_decode((4ull << 16) | 0, &r), DCPX_ROUTE_EXT);
    CHECK_EQ(r.sess, 3);
    CHECK_EQ(dcpx_svc_decode((5ull << 16) | 0, &r), DCPX_ROUTE_INVALID);
    CHECK_EQ(dcpx_svc_decode(0xffull << 16, &r), DCPX_ROUTE_INVALID);
    CHECK_EQ(dcpx_svc_decode((1ull << 24) | (1ull << 16), &r), DCPX_ROUTE_INVALID); /* reserved bits */
    CHECK_EQ(dcpx_svc_decode(1ull << 63, &r), DCPX_ROUTE_INVALID);
}

/* ---- 2. answers ---- */

TEST(probe0_is_the_v1_answer_plus_one_cap_bit)
{
    struct dcpf f;
    u64 a[6], b[6];

    dcpf_init(&f, 0x10010000000ull, 3456, 2234, 3456 * 4);
    f.hz = 120;
    for (int live = 0; live < 2; live++) {
        dcpf_probe(&f, live, a);
        dcpx_svc_probe0(&f, live, b);
        CHECK_EQ(b[0], a[0] | DCPF_CAP_DISPLAYS);
        for (int i = 1; i < 6; i++)
            CHECK_EQ(b[i], a[i]);
    }
    CHECK_EQ(b[5] & 0xffff, 1); /* agxkmd requires version 1 */
    CHECK_EQ(b[5] >> 16, 120);
    CHECK_EQ(b[1], DCPF_SLOTS);
    CHECK_EQ(b[3], 3456ull | (2234ull << 32));
    /* the new bit is not one the v1 core ever sets */
    f.fast = true;
    f.dcpirq = true;
    f.gate_us = 16000;
    dcpf_probe(&f, true, a);
    CHECK_EQ(a[0] & DCPF_CAP_DISPLAYS, 0);
    CHECK_EQ(DCPF_CAP_DISPLAYS, 1u << 10);
}

static struct dcpx_req ext_req(unsigned display, u32 op)
{
    struct dcpx_req r;

    CHECK_EQ(dcpx_svc_decode(((u64)display << 16) | op, &r), DCPX_ROUTE_EXT);
    return r;
}

TEST(state_follows_the_view)
{
    struct dcpx_svc_view v = {0};

    v.attach_rc = 1;
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_ABSENT);
    v.present = true;
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_ABSENT); /* present but never attached */
    v.attaching = true;
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_ATTACHING);
    v.attaching = false;
    v.attach_rc = 0;
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_ATTACHED);
    v.linked = true;
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_LINKED);
    v.modeset = true;
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_MODESET);
    v.dead = true;
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_DEAD);
    v = (struct dcpx_svc_view){.present = true, .attach_rc = -7, .step = 7}; /* a failed attach */
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_DEAD);
    v = (struct dcpx_svc_view){.attach_rc = 0, .dead = false}; /* not present wins */
    CHECK_EQ(dcpx_svc_state(&v), DCPX_ST_ABSENT);
}

TEST(probe_ext_layout)
{
    struct dcpx_svc_view v = {.present = true, .attach_rc = 0, .step = 9, .pipes = 2, .hz = 120, .width = 6016, .height = 3384};
    struct dcpx_req r = ext_req(3, DCPF_OP_PROBE);
    u64 o[6];

    memset(o, 0xee, sizeof o);
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_OK);
    CHECK_EQ(o[0], 1); /* attached */
    CHECK_EQ(o[1], (u64)DCPX_ST_ATTACHED | (9u << 8) | (2u << 16) | (2ull << 24) | (120ull << 32));
    CHECK_EQ(o[2], 6016ull | (3384ull << 32));
    CHECK_EQ(o[3], 0);
    CHECK_EQ(o[4], (u64)DCPF_SLOTS | (7u << 8)); /* W3: x5 = slots | home slot << 8 | mode_gen << 32 */
    CHECK_EQ(o[5], 0);
    v.linked = true;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 3);
    v.modeset = true;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 7);
    CHECK_EQ(o[1] & 0xff, DCPX_ST_MODESET);
    v.dead = true;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 8); /* only bit 3 */
    CHECK_EQ(o[1] & 0xff, DCPX_ST_DEAD);
    v = (struct dcpx_svc_view){.present = true, .attaching = true, .attach_rc = 1, .step = 5};
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 0);
    CHECK_EQ(o[1], (u64)DCPX_ST_ATTACHING | (5u << 8) | (2u << 16));
    v = (struct dcpx_svc_view){.attach_rc = 1};
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 0);
    CHECK_EQ(o[1] & 0xff, DCPX_ST_ABSENT);
    r = ext_req(1, DCPF_OP_PROBE);
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ((o[1] >> 16) & 0xff, 0); /* dcpext index */
}

/* W3 A1, an intended ABI change: STATUS(d) is the dcpf_status layout of display 0. The W1 counters (msgs / syslog / calls) are no longer in it
 * (monitor `dcpx` only; obtb does not read STATUS(d)). */
TEST(status_ext_is_the_display0_layout)
{
    struct dcpx_svc_view v = {.present = true, .attach_rc = 0, .msgs = 1234, .syslog_lines = 56, .cnt = {.calls = 9, .refused = 4}};
    struct dcpx_req r = ext_req(2, DCPF_OP_STATUS);
    struct dcpf f;
    u64 o[6], ref[6];

    /* no flip core: zeros, idle state in x3 (and the W1 counters are gone) */
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_OK);
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
    v.dead = true;
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_OK);
    CHECK_EQ(o[2], DCPF_ST_DEAD);
    CHECK_EQ(o[0] | o[1] | o[3] | o[4] | o[5], 0);
    /* with a flip core: the same words as dcpf_status, and x2 of the call clears event bits (ext2) */
    memset(&f, 0, sizeof f);
    dcpf_init(&f, 0x1000, 1920, 1080, 7680);
    f.seq_submitted = 5;
    f.seq_done = 4;
    f.events = 0x6;
    v = (struct dcpx_svc_view){.present = true, .attach_rc = 0, .flip = &f};
    struct dcpf g = f;
    dcpf_status(&g, 0, ref);
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_OK);
    CHECK_MEM(o, ref, sizeof o);
    CHECK_EQ(o[0], 5);
    CHECK_EQ(o[1], 4);
    CHECK_EQ(f.events, 0x6); /* ext does not clear */
    struct dcpx_svc_sess ss;
    dcpx_svc_sess_init(&ss, NULL, NULL);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &ss, 0x2, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[5], 0x6);
    CHECK_EQ(f.events, 0x4);
}

TEST(other_ops_of_a_display_have_no_session_in_w1)
{
    struct dcpx_svc_view v = {.present = true, .attach_rc = 0};
    u64 o[6];

    for (u32 op = 0; op <= DCPF_OP_TIMES; op++) {
        struct dcpx_req r = ext_req(1, op);

        memset(o, 0xee, sizeof o);
        if (op == DCPF_OP_PROBE || op == DCPF_OP_STATUS) {
            CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_OK);
            continue;
        }
        /* W3 A4: MAP / UNMAP / SHOW / GATE need the flip state (the glue calls dcpx_svc_map ...): the pure ext still says no session; IRQ and TIMES do not exist */
        CHECK_EQ(dcpx_svc_ext(&r, &v, o), op == DCPF_OP_IRQ || op == DCPF_OP_TIMES ? DCPF_E_INVALID : DCPF_E_NO_SESSION);
        for (int i = 0; i < 6; i++)
            CHECK_EQ(o[i], 0); /* nothing leaks to the guest */
    }
    struct dcpx_req r = ext_req(1, 8);
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_E_INVALID);
    r = ext_req(1, 0xffff);
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_E_INVALID);
    r = ext_req(1, DCPF_OP_SWAP);
    r.route = DCPX_ROUTE_FLIP; /* never called with the flip route */
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_E_INVALID);
}

/* ---- 3. tick scheduler ---- */

static u32 busy_mask;
static u32 lock_log;

static bool try_lock(void *ctx, unsigned i)
{
    (void)ctx;
    lock_log |= 1u << i;
    return !(busy_mask & (1u << i));
}

TEST(sched_round_robin_over_usable_sessions)
{
    struct dcpx_sched s = {0};
    int got[8];

    busy_mask = 0;
    for (int k = 0; k < 8; k++)
        got[k] = dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL);
    for (int k = 0; k < 8; k++)
        CHECK_EQ(got[k], k % 4);
    CHECK_EQ(s.visits, 8);
    CHECK_EQ(s.served[0], 2);
    CHECK_EQ(s.served[3], 2);
    /* sessions 1 and 3 only */
    s = (struct dcpx_sched){0};
    for (int k = 0; k < 4; k++)
        got[k] = dcpx_sched_pick(&s, 0xa, 0, try_lock, NULL);
    CHECK_EQ(got[0], 1);
    CHECK_EQ(got[1], 3);
    CHECK_EQ(got[2], 1);
    CHECK_EQ(got[3], 3);
}

TEST(sched_skips_a_busy_session_and_counts_it)
{
    struct dcpx_sched s = {0};

    busy_mask = 1u << 0;
    lock_log = 0;
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL), 1); /* 0 busy -> 1 in the same visit */
    CHECK_EQ(s.skipped_busy, 1);
    CHECK_EQ(s.served[0], 0);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL), 2);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL), 3);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL), 1); /* wraps past the busy one */
    CHECK_EQ(s.skipped_busy, 2);
    /* only one session is looked at per visit: no lock was tried after a success */
    busy_mask = 0;
    lock_log = 0;
    s = (struct dcpx_sched){0};
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL), 0);
    CHECK_EQ(lock_log, 1);
}

TEST(sched_all_busy_or_none_usable_serves_nobody)
{
    struct dcpx_sched s = {0};

    busy_mask = 0xf;
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL), -1);
    CHECK_EQ(s.skipped_busy, 4);
    CHECK_EQ(s.idle_visits, 1);
    busy_mask = 0;
    lock_log = 0;
    CHECK_EQ(dcpx_sched_pick(&s, 0, 0, try_lock, NULL), -1);
    CHECK_EQ(lock_log, 0); /* an unusable session is never locked */
    CHECK_EQ(s.idle_visits, 2);
    CHECK_EQ(s.visits, 2);
    /* a rotation that was all busy does not pin the same first session */
    s = (struct dcpx_sched){0};
    busy_mask = 0xf;
    dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL);
    busy_mask = 0;
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, try_lock, NULL), 1);
}

TEST(sched_message_cap_and_visit_time)
{
    struct dcpx_sched s = {0};

    CHECK_EQ(DCPX_SVC_MSGS_PER_VISIT, 4);
    CHECK_EQ(dcpx_sched_cap(0), 0);
    CHECK_EQ(dcpx_sched_cap(3), 3);
    CHECK_EQ(dcpx_sched_cap(4), 4);
    CHECK_EQ(dcpx_sched_cap(100), 4);
    dcpx_sched_done(&s, 5000);
    dcpx_sched_done(&s, 18000);
    dcpx_sched_done(&s, 700);
    CHECK_EQ(s.ns_max, 18000);
    CHECK_EQ(s.ns_sum, 23700);
    CHECK_EQ(s.timed, 3);
}

/* ---- 4. port calls ---- */

static u8 cbuf[0x100];

static struct dcpx_call mkcall(u32 id)
{
    struct dcpx_call c = {.hdr = 0x40, .group = 0, .id = id, .data_len = 0x30, .len = 0x80, .p = cbuf};

    memset(cbuf, 0, sizeof cbuf);
    return c;
}

static int answer(struct dcpx_svc_cnt *n, u32 id, struct dcpx_answer *a)
{
    struct dcpx_call c = mkcall(id);

    memset(a, 0xee, sizeof *a);
    return dcpx_svc_on_call(n, &c, a);
}

TEST(port_queries_get_pure_answers)
{
    static const struct {
        u32 id;
        u64 value;
    } q[] = {{DCPX_PC_GET_MAX_RATE, 0x1e}, {DCPX_PC_GET_MAX_LANES, 4}, {DCPX_PC_GET_SUPPORTS_HPD, 1}, {DCPX_PC_GET_SUPPORTS_DS, 0},
             {DCPX_PC_GET_MAX_DRIVE, 3}, {DCPX_PC_GET_RATE, 0}, {DCPX_PC_GET_LANES, 0}, {DCPX_PC_GET_DS, 0}, {DCPX_PC_GET_DRIVE, 0},
             {DCPX_PC_GET_LANE_MAP, 0}, {DCPX_PC_GET_VDM, 0}};
    struct dcpx_svc_cnt n = {0};
    struct dcpx_answer a;

    for (unsigned i = 0; i < sizeof q / sizeof q[0]; i++) {
        CHECK_EQ(answer(&n, q[i].id, &a), 0);
        CHECK_EQ(a.retcode, 0);
        CHECK_EQ(a.value, q[i].value);
    }
    CHECK_EQ(n.calls, sizeof q / sizeof q[0]);
    CHECK_EQ(n.refused, 0);
    CHECK_EQ(n.unknown, 0);
}

TEST(port_set_hints_is_echoed_with_a_zero_allocation)
{
    struct dcpx_svc_cnt n = {0};
    struct dcpx_answer a;
    struct dcpx_call c;
    u8 rep[0x100];

    CHECK_EQ(answer(&n, DCPX_PC_SET_HINTS, &a), 0);
    CHECK_EQ(a.main_ufp | a.peer_ufp | a.status, 0);
    CHECK_EQ(n.refused, 0);
    /* and it frames: the reply is a copy of the call with the allocation / status written */
    c = mkcall(DCPX_PC_SET_HINTS);
    c.len = 0xe0;
    cbuf[0x10] = 0x5a;
    CHECK_EQ(dcpx_svc_on_call(&n, &c, &a), 0);
    CHECK_EQ(dcpx_call_reply(rep, sizeof rep, &c, &a), 0xe0);
    CHECK_EQ(rep[0x10], 0x5a);
}

TEST(port_actions_are_refused_and_counted_without_stopping_the_session)
{
    static const u32 act[] = {DCPX_PC_ACTIVATE, DCPX_PC_DEACTIVATE, DCPX_PC_SET_RATE, DCPX_PC_WILL_CHANGE, DCPX_PC_DID_CHANGE,
                              DCPX_PC_SET_LANES, DCPX_PC_SET_DS, DCPX_PC_SET_DRIVE, DCPX_PC_SET_LANE_MAP, DCPX_PC_FORCE_HPD,
                              DCPX_PC_SET_RESOURCE};
    struct dcpx_svc_cnt n = {0};
    struct dcpx_answer a;

    for (unsigned i = 0; i < sizeof act / sizeof act[0]; i++) {
        CHECK_EQ(answer(&n, act[i], &a), 0); /* >= 0: the pump goes on */
        CHECK(a.retcode != 0);
    }
    CHECK_EQ(n.calls, sizeof act / sizeof act[0]);
    CHECK_EQ(n.refused, sizeof act / sizeof act[0]);
    CHECK_EQ(n.unknown, 0);
}

TEST(port_notices_are_acknowledged_and_unknown_ids_refused)
{
    struct dcpx_svc_cnt n = {0};
    struct dcpx_answer a;

    CHECK_EQ(answer(&n, DCPX_PC_INACTIVE_SINK, &a), 0);
    CHECK_EQ(a.retcode, 0);
    CHECK_EQ(answer(&n, DCPX_PC_NOT_RESPONDING, &a), 0);
    CHECK_EQ(answer(&n, DCPX_PC_BUSY_TIMEOUT, &a), 0);
    CHECK_EQ(answer(&n, DCPX_PC_NOT_STARTED, &a), 0);
    CHECK_EQ(n.noted, 4);
    CHECK_EQ(n.refused, 0);
    CHECK_EQ(answer(&n, 0x30, &a), 0);
    CHECK(a.retcode != 0);
    CHECK_EQ(n.unknown, 1);
    CHECK_EQ(n.refused, 1);
    CHECK_EQ(n.calls, 5);
}

/* ---- 5. hide plan ---- */

#define PGSZ 0x4000ull
#define MAXPG 1200
static struct fpage {
    u64 pa;
    u64 e[2048];
} fpg[MAXPG];
static unsigned nfpg;

static u64 ptr_of(u64 pa)
{
    return ((pa >> 14) << 10) | 1;
}

static u64 leaf_of(u64 pa)
{
    return (0xfffull << 40) | (pa >> 4) | 1;
}

static struct fpage *page_at(u64 pa)
{
    for (unsigned i = 0; i < nfpg; i++)
        if (fpg[i].pa == pa)
            return &fpg[i];
    return NULL;
}

static struct fpage *mkpage(u64 pa)
{
    struct fpage *p = page_at(pa);

    if (p)
        return p;
    CHECK(nfpg < MAXPG);
    p = &fpg[nfpg++];
    memset(p, 0, sizeof *p);
    p->pa = pa;
    return p;
}

static int f_rd64(void *ctx, u64 pa, u64 *v)
{
    struct fpage *p = page_at(pa & ~(PGSZ - 1));

    (void)ctx;
    if (!p || (pa & 7))
        return -1;
    *v = p->e[(pa & (PGSZ - 1)) / 8];
    return 0;
}

#define GRAM_BASE 0x800000000ull
#define GRAM_LEN 0x100000000ull
static bool f_gram(void *ctx, u64 pa, u64 len)
{
    (void)ctx;
    return pa < GRAM_BASE + GRAM_LEN && pa + len > GRAM_BASE;
}

/* a tree: L0 -> L1 -> L2 with one leaf (index 0 of the L2 page) per target */
static void tree(u64 l0, const u64 *tgt, unsigned n)
{
    struct fpage *p0 = mkpage(l0), *p1 = mkpage(l0 + PGSZ), *p2 = mkpage(l0 + 2 * PGSZ);

    p0->e[3] = ptr_of(l0 + PGSZ);
    p1->e[5] = ptr_of(l0 + 2 * PGSZ);
    for (unsigned i = 0; i < n; i++)
        p2->e[i] = leaf_of(tgt[i]);
}

#define POOL0 0x880000000ull /* inside guest RAM: the reserved pool, 2 MiB aligned */
#define OUTSIDE 0xb00000000ull /* not guest RAM */
#define IB_TBL 0xa00000000ull /* iBoot's tables, not guest RAM */

static struct dcpx_range forbid[] = {{0x8f0000000ull, 0x10000000ull}, {0x840000000ull, 0x1000000ull}};
static struct dcpx_range gmmio[] = {{0x290000000ull, 0x4000}};
static struct dcpx_range reserved[] = {{0x8e0000000ull, 0x100000}}; /* inside guest RAM */

static struct dcpx_hide_env env_of(void)
{
    return (struct dcpx_hide_env){.rd64 = f_rd64, .guest_ram = f_gram, .forbid = forbid, .nforbid = 2, .guest_mmio = gmmio,
                                  .nguest_mmio = 1, .reserved = reserved, .nreserved = 1};
}

/* session i: SID 23 on the DCP DART, SID 0 on the disp DART, trees at IB_TBL + i * 0x100000, pool at POOL0 + i * 4 MiB */
static void mksess(struct dcpx_hide_sess *s, unsigned i, const u64 *dcp_tgt, unsigned nd, const u64 *disp_tgt, unsigned np)
{
    u64 a = IB_TBL + i * 0x100000ull, b = a + 0x20000;

    memset(s, 0, sizeof *s);
    s->latched = true;
    s->pool = POOL0 + i * 0x400000ull;
    s->pool_len = 0x400000;
    tree(a, dcp_tgt, nd);
    tree(b, disp_tgt, np);
    s->dcp.nsid = 2;
    s->dcp.sid[0] = (struct dcpx_hide_sid){23, a};
    s->dcp.sid[1] = (struct dcpx_hide_sid){24, a}; /* the second SID shares the tables */
    s->disp.nsid = 1;
    s->disp.sid[0] = (struct dcpx_hide_sid){0, b};
    s->nmmio = 3;
    s->mmio[0] = (struct dcpx_range){0x2a0000000ull + i * 0x100000ull, 0x4000};
    s->mmio[1] = (struct dcpx_range){0x2b0000000ull + i * 0x100000ull, 0x8000};
    s->mmio[2] = (struct dcpx_range){0x2c0000000ull + i * 0x100000ull, 0x4000};
}

static struct dcpx_hide_plan plan;
static struct dcpx_hide_sess hs[DCPX_NSESS];

static void clear_all(void)
{
    nfpg = 0;
    memset(hs, 0, sizeof hs);
    memset(&plan, 0xcd, sizeof plan);
}

static int build(void)
{
    struct dcpx_hide_env e = env_of();

    return dcpx_hide_build(&plan, hs, &e);
}

TEST(hide_plan_one_session_lists_pool_tables_and_mmio)
{
    u64 d[] = {POOL0 + 0x1000 * 4, OUTSIDE}, p[] = {POOL0 + 0x8000, 0xc00000000ull};

    clear_all();
    mksess(&hs[0], 0, d, 2, p, 2);
    CHECK_EQ(build(), 0);
    CHECK(plan.ok);
    CHECK_EQ(plan.why, DCPX_HW_OK);
    CHECK_EQ(plan.planned, 1);
    CHECK_EQ(plan.latched, 1);
    /* the pool is one 2 MiB-aligned block range; each table page is a 16 KiB DRAM page range; three register ranges */
    CHECK_EQ(plan.rng[0].pa, POOL0);
    CHECK_EQ(plan.rng[0].len, 0x400000);
    CHECK_EQ(plan.rng[0].kind, DCPX_HR_DRAM_BLOCK);
    CHECK_EQ(plan.ntbl, 6); /* 3 + 3; the shared SID 24 adds none */
    u32 npage = 0, nmmio = 0;
    for (u32 i = 1; i < plan.nrng; i++) {
        npage += plan.rng[i].kind == DCPX_HR_DRAM_PAGE;
        nmmio += plan.rng[i].kind == DCPX_HR_MMIO_PAGE;
    }
    CHECK_EQ(npage, 2); /* the 3 + 3 table pages: two runs of contiguous pages, merged */
    CHECK_EQ(nmmio, 3);
    CHECK_EQ(plan.nrng, 1 + 2 + 3);
    CHECK(dcpx_hide_covers(&plan, POOL0 + 0x1000, 0x2000));
    CHECK(dcpx_hide_covers(&plan, IB_TBL, 3 * PGSZ));
    CHECK(!dcpx_hide_covers(&plan, POOL0 + 0x3ff000, 0x2000)); /* runs out of the pool */
    CHECK(!dcpx_hide_covers(&plan, GRAM_BASE, 0x4000));
    CHECK_EQ(plan.n_leaf, 4);
    CHECK_EQ(plan.n_leaf_hidden, 2);
    CHECK_EQ(plan.n_leaf_outside, 2);
}

/* dart-dispextN enable word 0x00010001: SIDs 0 AND 16, each with its own populated tree; the plan lists the table pages of both */
TEST(hide_plan_walks_sid_16_of_the_disp_dart_like_sid_0)
{
    u64 d[] = {OUTSIDE}, p[] = {POOL0 + 0x8000}, q[] = {POOL0 + 0xc000};
    u64 c = IB_TBL + 0x80000;

    clear_all();
    mksess(&hs[0], 0, d, 1, p, 1);
    tree(c, q, 1);
    hs[0].disp.nsid = 2;
    hs[0].disp.sid[1] = (struct dcpx_hide_sid){16, c};
    CHECK_EQ(build(), 0);
    CHECK(plan.ok);
    CHECK_EQ(plan.ntbl, 9); /* 3 (dcp) + 3 (disp SID 0) + 3 (disp SID 16) */
    CHECK(dcpx_hide_covers(&plan, c, 3 * PGSZ));
    CHECK_EQ(plan.n_leaf, 3);
    CHECK_EQ(plan.n_leaf_hidden, 2);
    /* an enabled SID 16 with no walkable table (no TTBR row / valid bit): fail closed */
    hs[0].disp.sid[1].l0 = 0;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_INCOMPLETE);
    CHECK(!plan.ok);
}

TEST(hide_plan_pool_not_2m_aligned_is_hidden_as_pages)
{
    u64 d[] = {OUTSIDE};

    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].pool = POOL0 + 0x4000;
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.rng[0].kind, DCPX_HR_DRAM_PAGE);
    CHECK_EQ(plan.rng[0].pa, POOL0 + 0x4000);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].pool_len = 0x200000; /* 2 MiB aligned, one block */
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.rng[0].kind, DCPX_HR_DRAM_BLOCK);
    CHECK_EQ(plan.rng[0].len, 0x200000);
}

/* R-D2: a leaf table page the attach never touched is still found and listed */
TEST(hide_plan_walks_an_l2_page_the_attach_never_touched)
{
    u64 d[] = {POOL0 + 0x4000}, p[] = {OUTSIDE};
    struct fpage *l1;
    u64 extra = IB_TBL + 0x50000;

    clear_all();
    mksess(&hs[0], 0, d, 1, p, 1);
    l1 = mkpage(IB_TBL + PGSZ); /* the DCP DART's L1 */
    l1->e[9] = ptr_of(extra);
    mkpage(extra)->e[77] = leaf_of(OUTSIDE + 0x40000);
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.ntbl, 7);
    CHECK(dcpx_hide_covers(&plan, extra, PGSZ));
    CHECK_EQ(plan.n_leaf, 3);
    /* and it is a table page of the plan: the tbl list names it at level 2 */
    int seen = 0;
    for (u32 i = 0; i < plan.ntbl; i++)
        if (plan.tbl[i].pa == extra) {
            seen++;
            CHECK_EQ(plan.tbl[i].level, 2);
        }
    CHECK_EQ(seen, 1);
}

TEST(hide_plan_refuses_a_leaf_into_guest_ram_outside_the_hidden_set)
{
    u64 d[] = {POOL0 + 0x4000, GRAM_BASE + 0x1000000}, p[] = {OUTSIDE};

    clear_all();
    mksess(&hs[0], 0, d, 2, p, 1);
    CHECK_EQ(build(), -1);
    CHECK(!plan.ok);
    CHECK_EQ(plan.why, DCPX_HW_LEAF_GUEST);
    CHECK_EQ(plan.why_sess, 0);
    CHECK_EQ(plan.why_pa, GRAM_BASE + 0x1000000);
    /* a leaf the attach never touched, in an extra L2 page, is refused as well */
    u64 d2[] = {POOL0 + 0x4000};
    clear_all();
    mksess(&hs[0], 0, d2, 1, p, 1);
    mkpage(IB_TBL + PGSZ)->e[9] = ptr_of(IB_TBL + 0x50000);
    mkpage(IB_TBL + 0x50000)->e[1] = leaf_of(GRAM_BASE + 0x2004000);
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_LEAF_GUEST);
    CHECK_EQ(plan.why_pa, GRAM_BASE + 0x2004000);
}

TEST(hide_plan_walks_a_long_carveout_list_and_finds_the_range_of_the_last_entry)
{
    /* the capture had 206 carveout entries; the EL2 glue refuses a list over its own cap (HIDE_RESV_MAX), the core takes any count */
    static struct dcpx_range many[206];
    u64 last = 0x8d0000000ull + 205 * 0x100000ull;
    u64 d[] = {last + 0x4000}, p[] = {OUTSIDE};
    struct dcpx_hide_env e = env_of();

    for (unsigned i = 0; i < 206; i++)
        many[i] = (struct dcpx_range){0x8d0000000ull + i * 0x100000ull, 0x100000};
    clear_all();
    mksess(&hs[0], 0, d, 1, p, 1);
    e.reserved = many;
    e.nreserved = 206;
    CHECK_EQ(dcpx_hide_build(&plan, hs, &e), 0);
    CHECK_EQ(plan.n_leaf_rsv, 1);
    CHECK(dcpx_hide_covers(&plan, last + 0x4000, PGSZ));
}

TEST(hide_plan_accepts_leaves_into_tables_pools_and_reserved_ranges)
{
    u64 d[] = {IB_TBL + PGSZ, POOL0 + 0x3f0000, 0x8e0000000ull + 0x4000}, p[] = {OUTSIDE};
    u64 gt = GRAM_BASE + 0x20000000ull;
    u64 t[] = {gt};

    clear_all();
    mksess(&hs[0], 0, d, 3, p, 1);
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.n_leaf, 4);
    CHECK_EQ(plan.n_leaf_hidden, 2);  /* the pool page and the iBoot-reserved page (both guest RAM, both hidden) */
    CHECK_EQ(plan.n_leaf_outside, 2); /* the table page of iBoot and OUTSIDE are not guest RAM */
    /* R-D2 review: a leaf into an iBoot reserved range is not hidden by itself: its 16 KiB page is added to the plan as a DRAM page range,
     * so the apply unmaps it and checks it again; the pool page and the table pages need no extra range */
    CHECK_EQ(plan.n_leaf_rsv, 1);
    CHECK(dcpx_hide_covers(&plan, 0x8e0000000ull + 0x4000, PGSZ));
    {
        unsigned extra = 0;

        for (u32 i = 0; i < plan.nrng; i++)
            if (plan.rng[i].pa == 0x8e0000000ull + 0x4000 && plan.rng[i].len == PGSZ && plan.rng[i].kind == DCPX_HR_DRAM_PAGE)
                extra++;
        CHECK_EQ(extra, 1);
    }
    CHECK(!dcpx_hide_covers(&plan, 0x8e0000000ull, PGSZ)); /* the rest of the reserved range stays as it was */
    /* a leaf into a table page that lies in guest RAM is fine because that page is hidden too */
    clear_all();
    mksess(&hs[0], 0, p, 1, p, 1);
    tree(gt, t, 1); /* L0 in guest RAM, its one leaf aims at its own L0 page */
    hs[0].dcp.sid[0] = (struct dcpx_hide_sid){23, gt};
    hs[0].dcp.nsid = 1;
    CHECK_EQ(build(), 0);
    CHECK(dcpx_hide_covers(&plan, gt, 3 * PGSZ));
    CHECK_EQ(plan.n_leaf_hidden, 1);
}

TEST(hide_plan_refuses_pool_and_register_range_faults)
{
    u64 d[] = {OUTSIDE};

    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].pool = POOL0 + 0x800;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_BAD_RANGE);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].pool_len = 0;
    CHECK_EQ(build(), -1); /* latched without a pool is incomplete, not a range fault */
    CHECK_EQ(plan.why, DCPX_HW_INCOMPLETE);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].pool = 0x8f0000000ull; /* the UEFI window */
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_FORBIDDEN);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].pool = 0x83ff00000ull; /* straddles into the FD range */
    hs[0].pool_len = 0x400000;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_FORBIDDEN);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].mmio[1].pa = 0x290000000ull; /* shares the page of a node the guest owns */
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_MMIO_SHARED);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].mmio[0].pa += 0x100;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_BAD_RANGE);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].mmio[0].pa = ~0ull - 0x1000 + 1 - 0x3000; /* ends at the wrap */
    hs[0].mmio[0].len = 0x8000;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_BAD_RANGE);
    /* two sessions with overlapping pools */
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    mksess(&hs[1], 1, d, 1, d, 1);
    hs[1].pool = hs[0].pool + 0x200000;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_POOL_OVERLAP);
    /* a table page of iBoot that lies on a forbidden range */
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].dcp.sid[0].l0 = 0x8f0000000ull;
    hs[0].dcp.nsid = 1;
    tree(0x8f0000000ull, d, 1);
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_FORBIDDEN);
}

TEST(hide_plan_refuses_bad_tables)
{
    u64 d[] = {OUTSIDE};

    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    mkpage(IB_TBL)->e[100] = 0x1234 << 10; /* non-zero, no valid bit */
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_BAD_ENTRY);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    mkpage(IB_TBL + PGSZ)->e[100] = ptr_of(IB_TBL + 0x60000) | (1ull << 41); /* subpage bits set: not iBoot's pointer form */
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_BAD_ENTRY);
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    mkpage(IB_TBL)->e[100] = ptr_of(IB_TBL + 0x70000); /* the page does not exist: unreadable */
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_READ);
    /* the same page as L1 and as L2 */
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    mkpage(IB_TBL + PGSZ)->e[100] = ptr_of(IB_TBL + PGSZ); /* the L1 points at itself as an L2 */
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_ALIAS);
    /* an L0 that is not page aligned */
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    hs[0].disp.sid[0].l0 += 0x1000;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_INCOMPLETE); /* not a walkable L0 */
    /* an invalid leaf (valid bit clear) maps nothing and is counted, not refused */
    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    mkpage(IB_TBL + 2 * PGSZ)->e[900] = 0x777 << 10;
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.n_leaf_invalid, 1);
}

TEST(hide_plan_refuses_too_many_tables_after_counting_every_one)
{
    u64 d[] = {OUTSIDE};
    const unsigned extra = DCPX_HIDE_MAX_TABLES + 76;

    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    CHECK(extra < 2048 - 100);
    struct fpage *l1 = mkpage(IB_TBL + PGSZ);
    for (unsigned i = 0; i < extra; i++) {
        l1->e[100 + i] = ptr_of(IB_TBL + 0x2000000 + i * PGSZ);
        if (i < 2000)
            mkpage(IB_TBL + 0x2000000 + i * PGSZ);
    }
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_TOO_MANY);
    CHECK(!plan.ok);
    CHECK_EQ(plan.ntbl, DCPX_HIDE_MAX_TABLES);
    CHECK_EQ(plan.ntbl + plan.ntbl_over, 3 + extra + 3); /* counted past the cap, none dropped from the count */
    CHECK_EQ(plan.sess_tbl[0], 3 + extra + 3);
}

/* 300 contiguous 16 KiB leaf pages in one carveout: one run (the build adds each leaf page, merging) and the plan is complete */
TEST(hide_plan_merges_300_contiguous_carveout_leaf_pages_into_one_run)
{
    static struct dcpx_range car[1] = {{0x8c0000000ull, 0x1000000}};
    static u64 tg[300];
    u64 p[] = {OUTSIDE};
    struct dcpx_hide_env e = env_of();
    u32 runs = 0;

    for (unsigned i = 0; i < 300; i++)
        tg[i] = car[0].pa + 0x40000 + i * PGSZ;
    clear_all();
    mksess(&hs[0], 0, tg, 300, p, 1);
    e.reserved = car;
    e.nreserved = 1;
    CHECK_EQ(dcpx_hide_build(&plan, hs, &e), 0);
    CHECK(plan.ok);
    CHECK_EQ(plan.n_leaf_rsv, 300);
    CHECK_EQ(plan.sess_rsv[0], 300);
    for (u32 i = 0; i < plan.nrng; i++)
        if (plan.rng[i].kind == DCPX_HR_DRAM_PAGE && plan.rng[i].pa == car[0].pa + 0x40000) {
            runs++;
            CHECK_EQ(plan.rng[i].len, 300 * PGSZ);
        }
    CHECK_EQ(runs, 1);
    CHECK_EQ(plan.nrng, 1 + 2 + 1 + 3); /* pool, two table runs, the carveout run, three register pages */
    CHECK(dcpx_hide_covers(&plan, car[0].pa + 0x40000, 300 * PGSZ));
    CHECK(!dcpx_hide_covers(&plan, car[0].pa + 0x40000 - PGSZ, PGSZ)); /* the rest of the carveout stays outside */
    CHECK(!dcpx_hide_covers(&plan, car[0].pa + 0x40000 + 300 * PGSZ, PGSZ));
}

TEST(hide_plan_counts_scattered_carveout_leaf_pages_as_runs)
{
    static struct dcpx_range car[1] = {{0x8c0000000ull, 0x1000000}};
    static u64 tg[100];
    u64 p[] = {OUTSIDE};
    struct dcpx_hide_env e = env_of();

    for (unsigned i = 0; i < 100; i++)
        tg[i] = car[0].pa + i * 2 * PGSZ; /* every other page */
    clear_all();
    mksess(&hs[0], 0, tg, 100, p, 1);
    e.reserved = car;
    e.nreserved = 1;
    CHECK_EQ(dcpx_hide_build(&plan, hs, &e), 0);
    CHECK_EQ(plan.n_leaf_rsv, 100);
    CHECK_EQ(plan.nrng, 1 + 2 + 100 + 3);
}

/* more runs than the cap: every leaf is still walked and counted, the build refuses once and the counts are all there */
TEST(hide_plan_over_the_range_cap_keeps_counting_and_refuses_once)
{
    static struct dcpx_range car[1] = {{0x8c0000000ull, 0x8000000}};
    static u64 tg[2048];
    const unsigned nleaf = DCPX_HIDE_MAX_RNG + 52;
    u64 p[] = {OUTSIDE}, x = IB_TBL + 0x50000;
    struct dcpx_hide_env e = env_of();

    for (unsigned i = 0; i < 2048; i++)
        tg[i] = car[0].pa + i * 2 * PGSZ;
    clear_all();
    mksess(&hs[0], 0, tg, 2048, p, 1);
    mkpage(IB_TBL + PGSZ)->e[9] = ptr_of(x); /* an extra L2 page with the rest of the leaves */
    for (unsigned i = 0; i < nleaf - 2048; i++)
        mkpage(x)->e[i] = leaf_of(car[0].pa + (2048 + i) * 2 * PGSZ);
    e.reserved = car;
    e.nreserved = 1;
    CHECK_EQ(dcpx_hide_build(&plan, hs, &e), -1);
    CHECK_EQ(plan.why, DCPX_HW_TOO_MANY);
    CHECK(!plan.ok);
    CHECK_EQ(plan.nrng, DCPX_HIDE_MAX_RNG);
    CHECK_EQ(plan.n_leaf_rsv, nleaf);
    CHECK_EQ(plan.n_leaf, nleaf + 1);
    CHECK_EQ(plan.nrng + plan.nrng_over, 1 + 3 + 3 + nleaf); /* pool, three table runs, three register pages, one run per leaf */
    CHECK_EQ(plan.ntbl_over, 0);
}

TEST(hide_plan_merges_overlapping_carveout_runs_of_two_sessions)
{
    static struct dcpx_range car[1] = {{0x8c0000000ull, 0x1000000}};
    static u64 t0[100], t1[100];
    u64 p[] = {OUTSIDE};
    struct dcpx_hide_env e = env_of();
    u32 runs = 0;

    for (unsigned i = 0; i < 100; i++) {
        t0[i] = car[0].pa + i * PGSZ;        /* pages 0..99 */
        t1[i] = car[0].pa + (50 + i) * PGSZ; /* pages 50..149 */
    }
    clear_all();
    mksess(&hs[0], 0, t0, 100, p, 1);
    mksess(&hs[1], 1, t1, 100, p, 1);
    e.reserved = car;
    e.nreserved = 1;
    CHECK_EQ(dcpx_hide_build(&plan, hs, &e), 0);
    CHECK_EQ(plan.n_leaf_rsv, 150);
    CHECK_EQ(plan.sess_rsv[0], 100);
    CHECK_EQ(plan.sess_rsv[1], 50);
    for (u32 i = 0; i < plan.nrng; i++)
        if (plan.rng[i].kind == DCPX_HR_DRAM_PAGE && plan.rng[i].pa >= car[0].pa && plan.rng[i].pa < car[0].pa + car[0].len) {
            runs++;
            CHECK_EQ(plan.rng[i].pa, car[0].pa);
            CHECK_EQ(plan.rng[i].len, 150 * PGSZ);
        }
    CHECK_EQ(runs, 1);
}

/* R-D4 */
TEST(hide_plan_holds_every_latched_session_and_refuses_an_incomplete_one)
{
    u64 d[] = {OUTSIDE};

    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    mksess(&hs[2], 2, d, 1, d, 1);
    mksess(&hs[1], 1, d, 1, d, 1);
    hs[1].latched = false; /* reserved pool, never mapped a leaf */
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.latched, 0x5);
    CHECK_EQ(plan.planned, 0x7); /* the unlatched pool is hidden as well (reserved set == hidden set) */
    CHECK(dcpx_hide_covers(&plan, hs[1].pool, hs[1].pool_len));
    CHECK(dcpx_hide_launch_ok(&plan, 0x5));
    CHECK(dcpx_hide_launch_ok(&plan, 0));
    CHECK(!dcpx_hide_launch_ok(&plan, 0x2)); /* session 1 latched after the plan was built: its tables were not walked */
    CHECK(!dcpx_hide_launch_ok(&plan, 0x8)); /* session 3 latched after the plan was built */
    CHECK(!dcpx_hide_launch_ok(&plan, 0x5 | 0x8));
    plan.ok = false;
    CHECK(!dcpx_hide_launch_ok(&plan, 0));
    CHECK(!dcpx_hide_launch_ok(NULL, 0));

    /* a failed attach (latched, the DARTs were read) goes into the plan like any other */
    clear_all();
    mksess(&hs[3], 3, d, 1, d, 1);
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.planned, 0x8);

    /* latched but nothing known about the DARTs */
    clear_all();
    mksess(&hs[1], 1, d, 1, d, 1);
    hs[1].dcp.nsid = 0;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_INCOMPLETE);
    CHECK_EQ(plan.why_sess, 1);
    clear_all();
    mksess(&hs[1], 1, d, 1, d, 1);
    hs[1].disp.sid[0].l0 = 0;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_INCOMPLETE);
    clear_all();
    mksess(&hs[1], 1, d, 1, d, 1);
    hs[1].nmmio = 0;
    CHECK_EQ(build(), -1);
    CHECK_EQ(plan.why, DCPX_HW_INCOMPLETE);
    CHECK(!plan.ok);
    CHECK(!dcpx_hide_launch_ok(&plan, 0x2));
    /* nobody latched and no pool: an empty, valid plan */
    clear_all();
    CHECK_EQ(build(), 0);
    CHECK_EQ(plan.planned, 0);
    CHECK_EQ(plan.nrng, 0);
    CHECK(dcpx_hide_launch_ok(&plan, 0));
}

/* ---- 6. MAP guest-RAM check (R-D6) ---- */

TEST(map_check_rules)
{
    u64 d[] = {OUTSIDE};
    struct dcpx_range el2[] = {{GRAM_BASE + 0x40000000ull, 0x2000000}};
    struct dcpx_map_rule m;

    clear_all();
    mksess(&hs[0], 0, d, 1, d, 1);
    CHECK_EQ(build(), 0);
    m = (struct dcpx_map_rule){.win_base = GRAM_BASE, .win_len = 0x100000000ull, .hide = &plan, .el2 = el2, .nel2 = 1};
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x10000000, 0x100000), DCPF_OK);
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE, 0x4000), DCPF_OK); /* the first page */
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x100000000ull - 0x4000, 0x4000), DCPF_OK); /* the last page */
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x10000000, DCPX_MAP_MAX_LEN), DCPF_OK);
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x10000000, DCPX_MAP_MAX_LEN + 0x4000), DCPF_E_INVALID);
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x10000000, 0), DCPF_E_INVALID);
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x10000000 + 0x1000, 0x4000), DCPF_E_INVALID);
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x10000000, 0x5000), DCPF_E_INVALID);
    CHECK_EQ(dcpx_map_check(&m, ~0ull - 0x3fff, 0x8000), DCPF_E_INVALID); /* wraps */
    CHECK_EQ(dcpx_map_check(&m, 0xffffffffffff8000ull, 0x4000), DCPF_E_DENIED); /* no wrap, far outside the window */
    CHECK_EQ(dcpx_map_check(&m, 0xffffffffffffc000ull, 0x4000), DCPF_E_INVALID); /* ends exactly at 2^64 */
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE - 0x4000, 0x4000), DCPF_E_DENIED);
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x100000000ull - 0x4000, 0x8000), DCPF_E_DENIED); /* ends past the window */
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x40000000ull + 0x1000000, 0x4000), DCPF_E_DENIED); /* EL2 */
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE + 0x3ffc0000ull, 0x80000), DCPF_E_DENIED);            /* overlaps EL2's start */
    CHECK_EQ(dcpx_map_check(&m, POOL0 + 0x10000, 0x4000), DCPF_E_DENIED);                       /* a pool page */
    CHECK_EQ(dcpx_map_check(&m, POOL0 - 0x4000, 0x8000), DCPF_E_DENIED);                        /* straddles the pool */
    /* an iBoot table page inside the window is denied too */
    clear_all();
    u64 gt = GRAM_BASE + 0x20000000ull;
    u64 t[] = {OUTSIDE};
    mksess(&hs[0], 0, t, 1, t, 1);
    tree(gt, t, 1);
    hs[0].dcp.sid[0].l0 = gt;
    hs[0].dcp.nsid = 1;
    CHECK_EQ(build(), 0);
    m.hide = &plan;
    CHECK_EQ(dcpx_map_check(&m, gt + PGSZ, 0x4000), DCPF_E_DENIED);
    CHECK_EQ(dcpx_map_check(&m, gt + 3 * PGSZ, 0x4000), DCPF_OK);
    /* no hide plan: only the window and EL2 count */
    m.hide = NULL;
    CHECK_EQ(dcpx_map_check(&m, gt + PGSZ, 0x4000), DCPF_OK);
    /* a rule without a window denies everything */
    m = (struct dcpx_map_rule){0};
    CHECK_EQ(dcpx_map_check(&m, GRAM_BASE, 0x4000), DCPF_E_DENIED);
}

/* ---- 7. the read-only gate of the attach ---- */

/* the W0 reads of a healthy dcpext: SYS / FE PS ACTUAL 0xf (the word reads 0xff), CPU_CONTROL RUN, dart-dcpext PROTECT 0xff, SIDs 23 + 24
 * enabled, both TTBRs valid */
static struct dcpx_gate_in gate_ok(void)
{
    struct dcpx_gate_in g = {.read_ok = true, .ps_sys = 0xff, .ps_fe = 0xff, .cpu_control = 0x10, .protect_dcp = 0xff, .en_dcp = 0x01800000,
                             .ttbr_dcp23 = 0x10bffdd1, .ttbr_disp0 = 0x10bffe01};

    return g;
}

TEST(gate_passes_the_w0_reads)
{
    struct dcpx_gate_in g = gate_ok();

    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_OK);
    g.ps_sys = 0xf4; /* TARGET 4, ACTUAL 0xf */
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_OK);
    g.cpu_control = 0x10 | 0x1; /* other bits do not matter */
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_OK);
}

TEST(gate_refuses_each_missing_fact)
{
    struct dcpx_gate_in g;

    g = gate_ok(); g.read_ok = false;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_READ);
    g = gate_ok(); g.ps_sys = 0x0f; /* ACTUAL 0, TARGET f */
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_PS);
    g = gate_ok(); g.ps_fe = 0x00;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_PS);
    g = gate_ok(); g.ps_fe = 0xef; /* ACTUAL 0xe */
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_PS);
    g = gate_ok(); g.cpu_control = 0;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_RUN);
    g = gate_ok(); g.protect_dcp = 0x00;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_PROTECT);
    g = gate_ok(); g.protect_dcp = 0xfe;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_PROTECT);
    g = gate_ok(); g.en_dcp = 0x01000000; /* SID 23 not enabled */
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_TTBR);
    g = gate_ok(); g.ttbr_dcp23 = 0x10bffdd0; /* valid bit clear */
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_TTBR);
    g = gate_ok(); g.ttbr_disp0 = 0;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_TTBR);
    /* an unreadable word wins over everything else, and an all-ones read of a dead block is no health */
    g = gate_ok(); g.read_ok = false; g.cpu_control = 0;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_READ);
    g = gate_ok(); g.ps_sys = g.ps_fe = g.cpu_control = g.protect_dcp = g.en_dcp = g.ttbr_dcp23 = g.ttbr_disp0 = 0xffffffffu;
    CHECK_EQ(dcpx_gate_check(&g), DCPX_GATE_READ);
}

/* ---- R-D5: the reserved set is the hidden set ---- */

static bool in_set(const struct dcpx_range *set, u32 n, u64 pa, u64 len)
{
    for (u32 i = 0; i < n; i++)
        if (pa >= set[i].pa && pa + len <= set[i].pa + set[i].len)
            return true;
    return false;
}

TEST(hidden_dram_set_equals_the_reserved_pools_plus_the_table_pages)
{
    u64 d[] = {POOL0 + 0x1000 * 4, OUTSIDE}, p[] = {POOL0 + 0x8000, 0xc00000000ull};
    struct dcpx_range reserved_set[DCPX_NSESS + DCPX_HIDE_MAX_TABLES];
    u32 nres = 0;

    clear_all();
    for (unsigned i = 0; i < 3; i++)
        mksess(&hs[i], i, d, 2, p, 2);
    hs[1].latched = false; /* a reserved pool no leaf was mapped into */
    mksess(&hs[3], 3, d, 2, p, 2);
    hs[3].latched = false;
    hs[3].pool = 0; /* no pool reserved for session 3 (a refused reserve): nothing to hide for it */
    hs[3].pool_len = 0;
    CHECK_EQ(build(), 0);
    /* the reserved set: the pools the glue reserved, and the table pages of the latched sessions' walked trees */
    for (unsigned i = 0; i < DCPX_NSESS; i++)
        if (hs[i].pool_len)
            reserved_set[nres++] = (struct dcpx_range){hs[i].pool, hs[i].pool_len};
    for (u32 t = 0; t < plan.ntbl; t++)
        if (!in_set(reserved_set, nres, plan.tbl[t].pa, 0x4000))
            reserved_set[nres++] = (struct dcpx_range){plan.tbl[t].pa, 0x4000};
    /* every DRAM range of the plan is in the reserved set ... */
    for (u32 i = 0; i < plan.nrng; i++)
        if (plan.rng[i].kind != DCPX_HR_MMIO_PAGE)
            for (u64 a = plan.rng[i].pa; a < plan.rng[i].pa + plan.rng[i].len; a += 0x4000) /* merged runs: page by page */
                CHECK(in_set(reserved_set, nres, a, 0x4000));
    /* ... and every reserved range is covered by the plan (a pool of an unlatched session included) */
    for (u32 i = 0; i < nres; i++)
        CHECK(dcpx_hide_covers(&plan, reserved_set[i].pa, reserved_set[i].len));
    CHECK(dcpx_hide_covers(&plan, hs[1].pool, hs[1].pool_len));
    CHECK(!dcpx_hide_covers(&plan, POOL0 + 3 * 0x400000ull, 0x1000)); /* session 3's would-be pool was never reserved: not hidden */
    /* no register range is DRAM */
    for (u32 i = 0; i < plan.nrng; i++)
        if (plan.rng[i].kind == DCPX_HR_MMIO_PAGE)
            CHECK(plan.rng[i].pa < 0x400000000ull);
}

/* ======================================================================================================================================== */
/* W2: the DPX link, bind, forward queue and ops (the plan's commit 4) */

#define W_PORT3 0x0000802100000101ull /* typed by hand: port 3 = atc2, dpin 0 */
#define W_PORT2 0x0000801100000101ull /* port 2 = atc1 */
#define S1 1000000ull

static struct dcpx_svc_view good_view(void)
{
    return (struct dcpx_svc_view){.present = true, .attach_rc = 0, .step = 9, .pipes = 1};
}

TEST(w2_decode_table)
{
    struct dcpx_req r;

    CHECK_EQ(dcpx_svc_decode(8, &r), DCPX_ROUTE_SVC); /* display 0 op 8 */
    CHECK_EQ(r.op, 8);
    CHECK_EQ(r.display, 0);
    for (u32 op = 0; op <= 7; op++) /* the flip ops stay */
        CHECK_EQ(dcpx_svc_decode(op, &r), DCPX_ROUTE_FLIP);
    CHECK_EQ(dcpx_svc_decode(0xffff, &r), DCPX_ROUTE_FLIP); /* the flip core judges the rest */
    for (u32 d = 1; d <= 4; d++)
        for (u32 op = 8; op <= 10; op++) {
            CHECK_EQ(dcpx_svc_decode(((u64)d << 16) | op, &r), DCPX_ROUTE_EXT);
            CHECK_EQ(r.op, op);
            CHECK_EQ(r.sess, d - 1);
        }
    CHECK_EQ(dcpx_svc_decode((5ull << 16) | 8, &r), DCPX_ROUTE_INVALID);
    /* W2b: display 0 op 11 (DPX_EV_ACK) is the SVC route too; the other display-0 ops above 7 stay the flip core's */
    CHECK_EQ(dcpx_svc_decode(DCPX_OP_DPX_EV_ACK, &r), DCPX_ROUTE_SVC);
    CHECK_EQ(r.op, 11);
    CHECK_EQ(r.display, 0);
    /* W3: display 0 op 14 (DISPLAY_EV) is the SVC route; 12 and 13 (d >= 1 ops) on display 0 are the flip core's to refuse */
    CHECK_EQ(dcpx_svc_decode(DCPX_OP_DISPLAY_EV, &r), DCPX_ROUTE_SVC);
    CHECK_EQ(r.op, 14);
    CHECK_EQ(dcpx_svc_decode(DCPX_OP_MODES, &r), DCPX_ROUTE_FLIP);
    CHECK_EQ(dcpx_svc_decode(DCPX_OP_SET_MODE, &r), DCPX_ROUTE_FLIP);
    CHECK_EQ(dcpx_svc_decode((5ull << 16) | 14, &r), DCPX_ROUTE_INVALID);
    for (u32 op = 9; op <= 0x20; op++)
        if (op != DCPX_OP_DPX_EV_ACK && op != DCPX_OP_DISPLAY_EV)
            CHECK_EQ(dcpx_svc_decode(op, &r), DCPX_ROUTE_FLIP);
    CHECK_EQ(dcpx_svc_decode((5ull << 16) | 11, &r), DCPX_ROUTE_INVALID);
    CHECK_EQ(dcpx_svc_decode((1ull << 24) | 11, &r), DCPX_ROUTE_INVALID); /* reserved bits */
    /* display 1..4 op 11 is EXT and ext2 refuses it (the ack is display 0 only) */
    for (u32 d = 1; d <= 4; d++)
        CHECK_EQ(dcpx_svc_decode(((u64)d << 16) | 11, &r), DCPX_ROUTE_EXT);
    /* ops 11 and up of a display: routed EXT and answered DCPF_E_INVALID (ext2), nothing leaks */
    struct dcpx_svc_sess s;
    struct dcpx_svc_view v = good_view();
    u64 o[6];
    dcpx_svc_sess_init(&s, NULL, NULL);
    for (u32 op = 11; op <= 0x20; op++) {
        if (op == DCPX_OP_MODES || op == DCPX_OP_SET_MODE || op == DCPX_OP_EDID_CHUNK) /* W3: real ops of d >= 1, own tests */
            continue;
        CHECK_EQ(dcpx_svc_decode((1ull << 16) | op, &r), DCPX_ROUTE_EXT); /* 14 on d >= 1 is INVALID too */
        memset(o, 0xee, sizeof o);
        CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_E_INVALID);
        for (int i = 0; i < 6; i++)
            CHECK_EQ(o[i], 0);
    }
    CHECK_EQ(dcpx_svc_decode((1ull << 16) | 0xffff, &r), DCPX_ROUTE_EXT);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_E_INVALID);
    /* W1: dcpx_svc_ext without a session context still refuses 8..10 as before */
    r = ext_req(1, 8);
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_E_INVALID);
}

TEST(w2_pick_skips_dead_bound_failed_and_absent)
{
    struct dcpx_svc_view v[4];
    struct dcpx_link l[4];

    memset(l, 0, sizeof l);
    for (int i = 0; i < 4; i++)
        v[i] = good_view();
    CHECK_EQ(dcpx_link_pick(v, l), 0);
    l[0].bound = true;
    CHECK_EQ(dcpx_link_pick(v, l), 1);
    v[1].dead = true;
    CHECK_EQ(dcpx_link_pick(v, l), 2);
    v[2].attach_rc = -5; /* a failed attach */
    CHECK_EQ(dcpx_link_pick(v, l), 3);
    v[3].attaching = true;
    CHECK_EQ(dcpx_link_pick(v, l), DCPF_E_NO_PIPE);
    v[3].attaching = false;
    v[3].present = false;
    CHECK_EQ(dcpx_link_pick(v, l), DCPF_E_NO_PIPE);
    v[3].present = true;
    v[3].attach_rc = 1; /* never run */
    CHECK_EQ(dcpx_link_pick(v, l), DCPF_E_NO_PIPE);
    v[3].attach_rc = 0;
    CHECK_EQ(dcpx_link_pick(v, l), 3);
    l[3].bound = true;
    CHECK_EQ(dcpx_link_pick(v, l), DCPF_E_NO_PIPE); /* all bound or unusable */
    CHECK_EQ(DCPF_E_NO_PIPE, -7);
}

TEST(w2_bind_refusals_and_words)
{
    struct dcpx_link l;

    memset(&l, 0, sizeof l);
    CHECK_EQ(dcpx_link_bind(&l, 1, 0, 0, 0), DCPF_E_INVALID); /* port 1 never */
    CHECK_EQ(dcpx_link_bind(&l, 4, 0, 0, 0), DCPF_E_INVALID);
    CHECK_EQ(dcpx_link_bind(&l, 0, 0, 0, 0), DCPF_E_INVALID);
    CHECK_EQ(dcpx_link_bind(&l, 0x102, 0, 0, 0), DCPF_E_INVALID);
    CHECK_EQ(dcpx_link_bind(&l, 3, 2, 0, 0), DCPF_E_INVALID); /* k 2: only DP-IN 0 and 1 (W5) */
    CHECK_EQ(dcpx_link_bind(&l, 3, 0, 2, 0), DCPF_E_INVALID); /* only bit 0 (FWD) is a flag */
    CHECK_EQ(dcpx_link_bind(&l, 3, 0, 3, 0), DCPF_E_INVALID);
    CHECK_EQ(dcpx_link_bind(&l, 3, 2, DCPX_TUN_FLAG_FWD, 0), DCPF_E_INVALID); /* k 2 with FWD */
    CHECK(!l.bound);
    CHECK_EQ(l.stage, DCPX_LK_IDLE);
    CHECK_EQ(dcpx_link_bind(&l, 3, 0, 0, 5), DCPF_OK);
    CHECK(l.bound);
    CHECK_EQ(l.word, W_PORT3);
    CHECK_EQ(l.stage, DCPX_LK_VALIDATE);
    CHECK_EQ(dcpx_link_bind(&l, 2, 0, 0, 5), DCPF_E_BUSY); /* bound */
    memset(&l, 0, sizeof l);
    CHECK_EQ(dcpx_link_bind(&l, 2, 0, 0, 5), DCPF_OK);
    CHECK_EQ(l.word, W_PORT2);
    CHECK_EQ(l.port, 2);
}

/* drive a link by hand: returns the op posted (0 none) */
static u32 nxt(struct dcpx_link *l, u64 t, u64 *word, int *hpd)
{
    u32 op = 0;
    u64 w = 0xdead;
    int h = 7;
    u32 r = dcpx_link_next(l, t, &op, &w, &h);

    if (r)
        CHECK_EQ(r, op);
    if (word)
        *word = w;
    if (hpd)
        *hpd = h;
    return r;
}

TEST(w2_post_order_and_one_outstanding)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    CHECK_EQ(nxt(&l, 0, &w, &h), 0); /* not bound: nothing */
    CHECK_EQ(dcpx_link_bind(&l, 3, 0, 0, 100), DCPF_OK);
    CHECK_EQ(nxt(&l, 100, &w, &h), DCPX_AP_VALIDATE);
    CHECK_EQ(w, W_PORT3);
    CHECK_EQ(l.posted_op, DCPX_AP_VALIDATE);
    CHECK_EQ(nxt(&l, 101, &w, &h), 0); /* one outstanding: nothing more until its result */
    CHECK_EQ(nxt(&l, 5000, &w, &h), 0);
    dcpx_link_on_result(&l, DCPX_AP_CONNECT_TO, 0, 200); /* not the outstanding op: ignored */
    CHECK_EQ(l.posted_op, DCPX_AP_VALIDATE);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, 300);
    CHECK_EQ(l.stage, DCPX_LK_CONNECT);
    CHECK_EQ(l.posted_op, 0);
    CHECK_EQ(nxt(&l, 310, &w, &h), DCPX_AP_CONNECT_TO);
    CHECK_EQ(w, W_PORT3);
    CHECK_EQ(nxt(&l, 311, &w, &h), 0);
    dcpx_link_on_result(&l, DCPX_AP_CONNECT_TO, 0, 400);
    CHECK_EQ(l.stage, DCPX_LK_REQUEST);
    CHECK_EQ(nxt(&l, 410, &w, &h), DCPX_AP_DISPLAY_REQUEST);
    CHECK_EQ(l.t_request_us, 410);
    CHECK_EQ(nxt(&l, 411, &w, &h), 0);
    dcpx_link_on_result(&l, DCPX_AP_DISPLAY_REQUEST, 0, 500);
    CHECK(l.req_done);
    CHECK_EQ(l.stage, DCPX_LK_REQUEST); /* waits for the first call */
    CHECK_EQ(nxt(&l, 600, &w, &h), 0);  /* nothing is due; displayRequest is not posted twice */
    CHECK_EQ(l.rc[0] | l.rc[1] | l.rc[2], 0);
}

TEST(w2_reply_ceiling_fails_with_the_stage_named)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    dcpx_link_bind(&l, 3, 0, 0, 0);
    nxt(&l, 0, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, 10);
    CHECK_EQ(nxt(&l, 20, &w, &h), DCPX_AP_CONNECT_TO);
    CHECK_EQ(nxt(&l, 20 + S1 * 2 - 1, &w, &h), 0);
    CHECK_EQ(l.stage, DCPX_LK_CONNECT); /* 1 us short of the ceiling */
    CHECK_EQ(nxt(&l, 20 + S1 * 2, &w, &h), 0);
    CHECK_EQ(l.stage, DCPX_LK_FAILED);
    CHECK_STR(dcpx_link_fail_name(l.fail), "connect");
    CHECK_EQ(l.posted_op, 0);
    CHECK_EQ(nxt(&l, 20 + S1 * 9, &w, &h), 0); /* a failed link posts nothing */
    dcpx_link_on_result(&l, DCPX_AP_CONNECT_TO, 0, 20 + S1 * 9); /* a late result does not revive it */
    CHECK_EQ(l.stage, DCPX_LK_FAILED);
    /* a nonzero reason fails at once, named by the post */
    memset(&l, 0, sizeof l);
    dcpx_link_bind(&l, 3, 0, 0, 0);
    nxt(&l, 0, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 3, 5);
    CHECK_EQ(l.stage, DCPX_LK_FAILED);
    CHECK_STR(dcpx_link_fail_name(l.fail), "validate");
    CHECK_EQ(l.rc[0], 3);
}

TEST(w2_first_call_ceiling)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    dcpx_link_bind(&l, 2, 0, 0, 0);
    nxt(&l, 0, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, 1);
    nxt(&l, 2, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_CONNECT_TO, 0, 3);
    CHECK_EQ(nxt(&l, 4, &w, &h), DCPX_AP_DISPLAY_REQUEST);
    dcpx_link_on_result(&l, DCPX_AP_DISPLAY_REQUEST, 0, 1000);
    CHECK_EQ(nxt(&l, 1000 + S1 * 2 - 1, &w, &h), 0);
    CHECK_EQ(l.stage, DCPX_LK_REQUEST);
    CHECK_EQ(nxt(&l, 1000 + S1 * 2, &w, &h), 0);
    CHECK_EQ(l.stage, DCPX_LK_FAILED);
    CHECK_STR(dcpx_link_fail_name(l.fail), "first-call");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_FAILED), "failed");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_LINKING), "linking");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_IDLE), "idle");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_VALIDATE), "validate");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_CONNECT), "connect");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_REQUEST), "request");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_RELEASING), "releasing");
    CHECK_STR(dcpx_link_stage_name(DCPX_LK_LINKED), "linked");
    CHECK_STR(dcpx_link_stage_name(99), "?");
}

TEST(w2_calls_move_to_linking_and_record_the_order)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    dcpx_link_on_call(&l, 0x1a, 5); /* unbound: ignored */
    CHECK_EQ(l.calls_since_bind, 0);
    dcpx_link_bind(&l, 3, 0, 0, 0);
    nxt(&l, 0, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, 1);
    nxt(&l, 2, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_CONNECT_TO, 0, 3);
    nxt(&l, 4, &w, &h);
    dcpx_link_on_call(&l, DCPX_PC_GET_VDM, 4000); /* the call may come before the reply of displayRequest */
    CHECK_EQ(l.stage, DCPX_LK_LINKING);
    CHECK_EQ(l.first_call_us, 4000 - 4);
    dcpx_link_on_call(&l, DCPX_PC_GET_SUPPORTS_HPD, 4100);
    CHECK_EQ(l.first_call_us, 3996); /* only the first counts */
    dcpx_link_on_result(&l, DCPX_AP_DISPLAY_REQUEST, 0, 4200);
    CHECK_EQ(l.stage, DCPX_LK_LINKING);
    CHECK_EQ(l.calls_since_bind, 2);
    CHECK_EQ(l.norder, 2);
    CHECK_EQ(l.order[0], 0x1a);
    CHECK_EQ(l.order[1], 0x12);
    CHECK_EQ(nxt(&l, 4300 + S1 * 5, &w, &h), 0); /* no first-call ceiling once linking */
    CHECK_EQ(l.stage, DCPX_LK_LINKING);
    /* the order list holds 16 ids and counting goes on */
    for (u32 i = 0; i < 20; i++)
        dcpx_link_on_call(&l, i, 5000);
    CHECK_EQ(l.norder, DCPX_LINK_ORDER);
    CHECK_EQ(l.calls_since_bind, 22);
    CHECK_EQ(l.order[15], 13); /* 0x1a, 0x12, then 0..13 */
}

TEST(w2_hpd_after_activate_reply)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    dcpx_link_bind(&l, 3, 0, 0, 0);
    nxt(&l, 0, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, 1);
    nxt(&l, 2, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_CONNECT_TO, 0, 3);
    nxt(&l, 4, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_DISPLAY_REQUEST, 0, 5);
    dcpx_link_on_call(&l, 0x1a, 6);
    CHECK_EQ(nxt(&l, 7, &w, &h), 0);
    l.hpd_pending = true;
    l.hpd_val = 1;
    CHECK_EQ(nxt(&l, 8, &w, &h), DCPX_AP_HPD);
    CHECK_EQ(h, 1);
    CHECK(!l.hpd_pending);
    CHECK_EQ(nxt(&l, 9, &w, &h), 0);
    dcpx_link_on_result(&l, DCPX_AP_HPD, 0, 10);
    CHECK_EQ(l.stage, DCPX_LK_LINKING);
    CHECK_EQ(l.rc[4], 0);
}

TEST(w2_unbind_posts_release_then_hpd_0_then_idle)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    CHECK_EQ(dcpx_link_unbind(&l, 0), DCPF_OK); /* idle: nothing to do */
    CHECK_EQ(l.stage, DCPX_LK_IDLE);
    dcpx_link_bind(&l, 3, 0, 0, 0);
    CHECK_EQ(dcpx_link_unbind(&l, 1), DCPF_OK); /* nothing was ever posted: straight to idle */
    CHECK(!l.bound);
    CHECK_EQ(l.stage, DCPX_LK_IDLE);
    /* a linked one */
    dcpx_link_bind(&l, 3, 0, 0, 10);
    nxt(&l, 10, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, 11);
    nxt(&l, 12, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_CONNECT_TO, 0, 13);
    nxt(&l, 14, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_DISPLAY_REQUEST, 0, 15);
    dcpx_link_on_call(&l, 0x1a, 16);
    CHECK_EQ(dcpx_link_unbind(&l, 20), DCPF_OK);
    CHECK_EQ(l.stage, DCPX_LK_RELEASING);
    CHECK(l.bound);
    CHECK_EQ(dcpx_link_bind(&l, 3, 0, 0, 21), DCPF_E_BUSY); /* releasing */
    CHECK_EQ(dcpx_link_unbind(&l, 21), DCPF_OK);            /* idempotent while releasing */
    CHECK_EQ(nxt(&l, 22, &w, &h), DCPX_AP_DISPLAY_RELEASE);
    CHECK_EQ(nxt(&l, 23, &w, &h), 0); /* one outstanding */
    dcpx_link_on_result(&l, DCPX_AP_DISPLAY_RELEASE, 0, 24);
    CHECK_EQ(nxt(&l, 25, &w, &h), DCPX_AP_HPD);
    CHECK_EQ(h, 0);
    dcpx_link_on_result(&l, DCPX_AP_HPD, 1, 26); /* a failed release step does not hold the unbind */
    CHECK_EQ(nxt(&l, 27, &w, &h), 0);
    CHECK(!l.bound);
    CHECK_EQ(l.stage, DCPX_LK_IDLE);
    CHECK_EQ(dcpx_link_bind(&l, 2, 0, 0, 30), DCPF_OK); /* free again, counters cleared */
    CHECK_EQ(l.calls_since_bind, 0);
    CHECK_EQ(l.norder, 0);
    /* a release whose post gets no reply ends at the ceiling, not never */
    nxt(&l, 30, &w, &h);
    CHECK_EQ(dcpx_link_unbind(&l, 31), DCPF_OK); /* validate still outstanding */
    CHECK_EQ(nxt(&l, 32, &w, &h), 0);
    CHECK_EQ(l.stage, DCPX_LK_RELEASING);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, 33); /* answered: not a release step, ignored for the release order */
    CHECK_EQ(nxt(&l, 34, &w, &h), DCPX_AP_DISPLAY_RELEASE);
    CHECK_EQ(nxt(&l, 34 + S1 * 2, &w, &h), 0); /* its reply never comes: ceiling, step on */
    CHECK_EQ(nxt(&l, 34 + S1 * 2 + 1, &w, &h), DCPX_AP_HPD);
    CHECK_EQ(nxt(&l, 34 + S1 * 4 + 1, &w, &h), 0);
    CHECK(!l.bound);
    CHECK_EQ(l.stage, DCPX_LK_IDLE);
    /* a failed link is released the same way */
    memset(&l, 0, sizeof l);
    dcpx_link_bind(&l, 3, 0, 0, 0);
    nxt(&l, 0, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 5, 1);
    CHECK_EQ(l.stage, DCPX_LK_FAILED);
    CHECK_EQ(dcpx_link_bind(&l, 3, 0, 0, 2), DCPF_E_BUSY); /* still bound until it is taken down */
    CHECK_EQ(dcpx_link_unbind(&l, 2), DCPF_OK);
    CHECK_EQ(nxt(&l, 3, &w, &h), DCPX_AP_DISPLAY_RELEASE);
}

/* ---- forward queue ---- */

static struct {
    u32 n, id[32], rc[32];
    u64 value[32];
} ans;

static void fwd_answer(void *ctx, u32 id, u32 rc, u64 value)
{
    (void)ctx;
    if (ans.n < 32) {
        ans.id[ans.n] = id;
        ans.rc[ans.n] = rc;
        ans.value[ans.n] = value;
    }
    ans.n++;
}

static struct dcpx_call fwd_call(u32 id, u32 v0, u32 v1)
{
    struct dcpx_call c = mkcall(id);

    memcpy(cbuf + 0x40 + 0x10, &v0, 4);
    memcpy(cbuf + 0x40 + 0x14, &v1, 4);
    c.hdr = 0x40;
    c.len = 0x40 + 0x40;
    c.data_len = 0x40;
    return c;
}

TEST(w2_fwd_push_get_reply_in_order)
{
    struct dcpx_fwd f;
    struct dcpx_fwd_ent e;
    u32 id = 0;

    memset(&ans, 0, sizeof ans);
    dcpx_fwd_init(&f, fwd_answer, NULL);
    CHECK(!dcpx_fwd_get(&f, &e));
    struct dcpx_call c = fwd_call(DCPX_PC_SET_RATE, 0x14, 0x7);
    CHECK_EQ(dcpx_fwd_push(&f, &c, 100), 0); /* tag 0 */
    c = fwd_call(DCPX_PC_ACTIVATE, 1, 2);
    CHECK_EQ(dcpx_fwd_push(&f, &c, 110), 1);
    CHECK(dcpx_fwd_get(&f, &e));
    CHECK_EQ(e.tag, 0);
    CHECK_EQ(e.id, DCPX_PC_SET_RATE);
    CHECK_EQ(e.value, 0x14ull | (7ull << 32));
    CHECK_EQ(e.t_us, 100);
    CHECK(dcpx_fwd_get(&f, &e)); /* get does not remove */
    CHECK_EQ(e.tag, 0);
    CHECK_EQ(dcpx_fwd_reply(&f, 1, 0, 0, 0, &id), DCPF_E_INVALID); /* not the head */
    CHECK_EQ(f.stale, 1);
    CHECK_EQ(ans.n, 0);
    CHECK_EQ(dcpx_fwd_reply(&f, 0, 0, 0x14, 0, &id), DCPF_OK);
    CHECK_EQ(id, DCPX_PC_SET_RATE);
    CHECK_EQ(ans.n, 1);
    CHECK_EQ(ans.id[0], DCPX_PC_SET_RATE);
    CHECK_EQ(ans.rc[0], 0);
    CHECK_EQ(ans.value[0], 0x14);
    CHECK(dcpx_fwd_get(&f, &e));
    CHECK_EQ(e.tag, 1);
    CHECK_EQ(e.id, DCPX_PC_ACTIVATE);
    CHECK_EQ(dcpx_fwd_reply(&f, 1, 5, 0, 0, &id), DCPF_OK);
    CHECK_EQ(ans.rc[1], 5);
    CHECK(!dcpx_fwd_get(&f, &e));
    CHECK_EQ(dcpx_fwd_reply(&f, 1, 0, 0, 0, &id), DCPF_E_INVALID); /* answered already: stale */
    CHECK_EQ(f.stale, 2);
    CHECK_EQ(f.pushed, 2);
    CHECK_EQ(f.replied, 2);
}

TEST(w2_fwd_tags_roll_0_to_15_and_depth_is_8)
{
    struct dcpx_fwd f;
    struct dcpx_fwd_ent e;
    u32 id;

    memset(&ans, 0, sizeof ans);
    dcpx_fwd_init(&f, fwd_answer, NULL);
    struct dcpx_call c = fwd_call(DCPX_PC_SET_LANES, 4, 0);
    for (int i = 0; i < 8; i++)
        CHECK_EQ(dcpx_fwd_push(&f, &c, 0), i);
    CHECK_EQ(dcpx_fwd_push(&f, &c, 0), -1); /* full */
    CHECK_EQ(f.full, 1);
    CHECK_EQ(f.n, 8);
    CHECK_EQ(ans.n, 0); /* the caller answers a refused push itself */
    for (int i = 0; i < 8; i++) {
        CHECK(dcpx_fwd_get(&f, &e));
        CHECK_EQ(e.tag, i);
        CHECK_EQ(dcpx_fwd_reply(&f, i, 0, 0, 0, &id), DCPF_OK);
    }
    for (int i = 8; i < 40; i++) { /* the tag goes on 8..15, 0..15, ... */
        CHECK_EQ(dcpx_fwd_push(&f, &c, 0), i & 15);
        CHECK_EQ(dcpx_fwd_reply(&f, i & 15, 0, 0, 0, &id), DCPF_OK);
    }
    CHECK_EQ(DCPX_FWD_DEPTH, 8);
    CHECK_EQ(DCPX_FWD_TAGS, 16);
}

TEST(w2_fwd_drive_words)
{
    struct dcpx_fwd f;
    struct dcpx_fwd_ent e;
    struct dcpx_call c = fwd_call(DCPX_PC_SET_DRIVE, 0, 0);
    u32 w[4] = {0x11111111, 0x22222222, 0x33333333, 0x44444444};

    dcpx_fwd_init(&f, fwd_answer, NULL);
    memcpy(cbuf + 0x40 + 0x20, w, sizeof w);
    CHECK_EQ(dcpx_fwd_push(&f, &c, 0), 0);
    CHECK(dcpx_fwd_get(&f, &e));
    CHECK_EQ(e.drive, 0x2222222211111111ull);
    memset(cbuf + 0x40 + 0x20, 0, 16);
    c = fwd_call(DCPX_PC_SET_RATE, 0, 0);
    memcpy(cbuf + 0x40 + 0x20, w, sizeof w); /* only SetDrive has drive words */
    dcpx_fwd_flush(&f);
    CHECK_EQ(dcpx_fwd_push(&f, &c, 0), 1);
    CHECK(dcpx_fwd_get(&f, &e));
    CHECK_EQ(e.drive, 0);
}

TEST(w2_fwd_expiry_answers_retcode_1)
{
    struct dcpx_fwd f;
    struct dcpx_fwd_ent e;

    memset(&ans, 0, sizeof ans);
    dcpx_fwd_init(&f, fwd_answer, NULL);
    struct dcpx_call c = fwd_call(DCPX_PC_ACTIVATE, 0, 0);
    dcpx_fwd_push(&f, &c, 1000);
    c = fwd_call(DCPX_PC_SET_RATE, 0, 0);
    dcpx_fwd_push(&f, &c, 1000 + 400000);
    CHECK_EQ(dcpx_fwd_expire(&f, 1000 + S1 - 1), 0);
    CHECK_EQ(ans.n, 0);
    CHECK_EQ(dcpx_fwd_expire(&f, 1000 + S1), 1); /* the head is 1 s old; the second is not */
    CHECK_EQ(ans.n, 1);
    CHECK_EQ(ans.id[0], DCPX_PC_ACTIVATE);
    CHECK_EQ(ans.rc[0], 1);
    CHECK_EQ(ans.value[0], 0);
    CHECK_EQ(f.timeout, 1);
    CHECK(dcpx_fwd_get(&f, &e));
    CHECK_EQ(e.id, DCPX_PC_SET_RATE);
    CHECK_EQ(dcpx_fwd_expire(&f, 1000 + 400000 + S1 + 5), 1);
    CHECK_EQ(f.timeout, 2);
    CHECK(!dcpx_fwd_get(&f, &e));
    CHECK_EQ(f.n, 0);
    /* a reply to an expired tag is stale */
    u32 id;
    CHECK_EQ(dcpx_fwd_reply(&f, 0, 0, 0, 0, &id), DCPF_E_INVALID);
}

TEST(w2_fwd_flush_answers_every_entry)
{
    struct dcpx_fwd f;

    memset(&ans, 0, sizeof ans);
    dcpx_fwd_init(&f, fwd_answer, NULL);
    CHECK_EQ(dcpx_fwd_flush(&f), 0);
    struct dcpx_call c = fwd_call(DCPX_PC_DID_CHANGE, 0, 0);
    dcpx_fwd_push(&f, &c, 0);
    c = fwd_call(DCPX_PC_WILL_CHANGE, 0, 0);
    dcpx_fwd_push(&f, &c, 0);
    CHECK_EQ(dcpx_fwd_flush(&f), 2);
    CHECK_EQ(ans.n, 2);
    CHECK_EQ(ans.id[0], DCPX_PC_DID_CHANGE); /* in queue order */
    CHECK_EQ(ans.id[1], DCPX_PC_WILL_CHANGE);
    CHECK_EQ(ans.rc[0], 1);
    CHECK_EQ(ans.rc[1], 1);
    CHECK_EQ(f.n, 0);
    CHECK_EQ(f.flushed, 2);
}

/* ---- the session handler ---- */

static int sess_answer(struct dcpx_svc_sess *s, u32 id, struct dcpx_answer *a)
{
    struct dcpx_call c = mkcall(id);

    memset(a, 0xee, sizeof *a);
    return dcpx_svc_sess_on_call(s, &c, a);
}

TEST(w2_on_call_with_fwd_off_answers_as_w1)
{
    struct dcpx_svc_sess s;
    struct dcpx_svc_cnt n = {0};
    struct dcpx_answer a, b;

    dcpx_svc_sess_init(&s, NULL, NULL);
    for (u32 id = 0; id <= DCPX_PC_MAX + 2; id++) { /* every id, incl. two unknown ones */
        CHECK_EQ(sess_answer(&s, id, &a), answer(&n, id, &b));
        CHECK_MEM(&a, &b, sizeof a);
    }
    CHECK_MEM(&s.cnt, &n, sizeof n);
    CHECK_EQ(s.fwd.n, 0);
    CHECK_EQ(s.fwd.pushed, 0);
}

TEST(w2_on_call_updates_the_link_order)
{
    struct dcpx_svc_sess s;
    struct dcpx_answer a;
    u64 w;
    int h;

    dcpx_svc_sess_init(&s, NULL, NULL);
    CHECK_EQ(sess_answer(&s, DCPX_PC_GET_VDM, &a), 0); /* unbound: no link bookkeeping */
    CHECK_EQ(s.link.calls_since_bind, 0);
    dcpx_link_bind(&s.link, 3, 0, 0, 0);
    nxt(&s.link, 0, &w, &h);
    dcpx_link_on_result(&s.link, DCPX_AP_VALIDATE, 0, 1);
    nxt(&s.link, 2, &w, &h);
    dcpx_link_on_result(&s.link, DCPX_AP_CONNECT_TO, 0, 3);
    nxt(&s.link, 4, &w, &h);
    s.now_us = 777;
    CHECK_EQ(sess_answer(&s, DCPX_PC_GET_VDM, &a), 0);
    CHECK_EQ(sess_answer(&s, DCPX_PC_GET_SUPPORTS_HPD, &a), 0);
    CHECK_EQ(s.link.stage, DCPX_LK_LINKING);
    CHECK_EQ(s.link.first_call_us, 773);
    CHECK_EQ(s.link.order[0], 0x1a);
    CHECK_EQ(s.link.order[1], 0x12);
    CHECK_EQ(s.cnt.calls, 3);
}

TEST(w2_on_call_with_fwd_on_pushes_the_five_hardware_actions_and_defers)
{
    struct dcpx_svc_sess s;
    struct dcpx_answer a;
    struct dcpx_fwd_ent e;
    static const u32 act[] = {DCPX_PC_ACTIVATE, DCPX_PC_DEACTIVATE, DCPX_PC_WILL_CHANGE, DCPX_PC_DID_CHANGE, DCPX_PC_SET_RATE};

    dcpx_svc_sess_init(&s, fwd_answer, NULL);
    s.fwd.on = true;
    /* queries and notices are as before */
    CHECK_EQ(sess_answer(&s, DCPX_PC_GET_MAX_RATE, &a), 0);
    CHECK_EQ(a.value, 0x1e);
    CHECK_EQ(sess_answer(&s, DCPX_PC_NOT_RESPONDING, &a), 0);
    CHECK_EQ(a.retcode, 0);
    CHECK_EQ(s.cnt.noted, 1);
    CHECK_EQ(s.fwd.n, 0);
    for (unsigned i = 0; i < 5; i++) {
        CHECK_EQ(sess_answer(&s, act[i], &a), DCPX_CALL_DEFER);
        CHECK_EQ(s.fwd.n, i + 1);
    }
    CHECK_EQ(DCPX_CALL_DEFER, 1);
    CHECK(dcpx_fwd_get(&s.fwd, &e));
    CHECK_EQ(e.id, DCPX_PC_ACTIVATE);
    CHECK_EQ(s.cnt.refused, 0);
    /* full: retcode 1 at once, the session goes on */
    for (unsigned i = 5; i < 8; i++)
        CHECK_EQ(sess_answer(&s, DCPX_PC_ACTIVATE, &a), DCPX_CALL_DEFER);
    CHECK_EQ(sess_answer(&s, DCPX_PC_ACTIVATE, &a), 0);
    CHECK_EQ(a.retcode, 1);
    CHECK_EQ(s.cnt.refused, 1);
    CHECK_EQ(s.fwd.full, 1);
    CHECK_EQ(s.fwd.n, 8);
    /* an unknown id is refused, not forwarded */
    dcpx_fwd_flush(&s.fwd);
    CHECK_EQ(sess_answer(&s, 0x77, &a), 0);
    CHECK_EQ(a.retcode, 1);
    CHECK_EQ(s.cnt.unknown, 1);
    CHECK_EQ(s.fwd.n, 0);
}

/* ---- the DPX ops ---- */

static u64 tun_x2(u32 port, u32 k, u32 dir, u32 flags)
{
    return (u64)port | ((u64)k << DCPX_TUN_K_SHIFT) | ((u64)dir << DCPX_TUN_DIR_SHIFT) | ((u64)flags << DCPX_TUN_FLAGS_SHIFT);
}

struct w2env {
    struct dcpx_svc_sess sess[4];
    struct dcpx_svc_sess *sp[4];
    struct dcpx_svc_view v[4];
};

static void w2env_init(struct w2env *e)
{
    memset(e, 0, sizeof *e);
    for (int i = 0; i < 4; i++) {
        dcpx_svc_sess_init(&e->sess[i], fwd_answer, NULL);
        e->sp[i] = &e->sess[i];
        e->v[i] = good_view();
    }
}

static s32 svc_up(struct w2env *e, u64 x2, u64 *o)
{
    struct dcpx_req r;

    CHECK_EQ(dcpx_svc_decode(DCPX_OP_DPX_TUNNEL, &r), DCPX_ROUTE_SVC);
    return dcpx_svc_svc(&r, e->v, e->sp, x2, 0x1234, 50, o);
}

static s32 ext_op(struct w2env *e, unsigned d, u32 op, u64 x2, u64 x3, u64 now, u64 *o)
{
    struct dcpx_req r = ext_req(d, op);

    return dcpx_svc_ext2(&r, &e->v[d - 1], &e->sess[d - 1], x2, x3, now, o);
}

TEST(w2_tunnel_up_display_0_picks_and_binds)
{
    struct w2env e;
    u64 o[6];

    w2env_init(&e);
    memset(o, 0xee, sizeof o);
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 1, 0), o), DCPF_OK);
    CHECK_EQ(o[0], 1); /* display 1 = session 0 */
    CHECK_EQ(o[1], DCPX_LK_VALIDATE);
    CHECK_EQ(o[2], W_PORT3);
    CHECK_EQ(o[3] | o[4] | o[5], 0);
    CHECK(e.sess[0].link.bound);
    CHECK_EQ(svc_up(&e, tun_x2(2, 0, 1, 0), o), DCPF_OK); /* the next free one */
    CHECK_EQ(o[0], 2);
    CHECK_EQ(o[2], W_PORT2);
    e.v[2].dead = true;
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 1, 0), o), DCPF_OK);
    CHECK_EQ(o[0], 4); /* 3 skipped: dead */
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 1, 0), o), DCPF_E_NO_PIPE);
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
}

TEST(w5_tunnel_up_dpin1_binds_dcpext2_only)
{
    struct w2env e;
    u64 o[6];

    w2env_init(&e);
    /* XDR B = atc1-dpin1 -> dcpext2 (the main pipe; dcpext3 is its peer), as macOS binds it (H0 capture), whatever is bound before */
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 1, 0), o), DCPF_OK);
    CHECK_EQ(o[0], 1);
    CHECK_EQ(svc_up(&e, tun_x2(3, 1, 1, 0), o), DCPF_OK);
    CHECK_EQ(o[0], 3); /* display 3 = session 2 */
    CHECK(e.sess[2].link.bound);
    CHECK_EQ(e.sess[2].link.k, 1);
    CHECK(!e.sess[1].link.bound);
    CHECK_EQ(svc_up(&e, tun_x2(3, 1, 1, 0), o), DCPF_E_NO_PIPE); /* dcpext2 is taken: no other pipe is offered */
    w2env_init(&e);
    e.v[2].dead = true;
    CHECK_EQ(svc_up(&e, tun_x2(3, 1, 1, 0), o), DCPF_E_NO_PIPE);
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
}

TEST(w2_tunnel_argument_refusals_come_before_the_pick)
{
    struct w2env e;
    struct dcpx_req r;
    u64 o[6];

    w2env_init(&e);
    CHECK_EQ(svc_up(&e, tun_x2(1, 0, 1, 0), o), DCPF_E_INVALID); /* port 1 */
    CHECK_EQ(svc_up(&e, tun_x2(4, 0, 1, 0), o), DCPF_E_INVALID);
    CHECK_EQ(svc_up(&e, tun_x2(3, 2, 1, 0), o), DCPF_E_INVALID); /* k 2: only DP-IN 0 and 1 (W5) */
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 1, 2), o), DCPF_E_INVALID); /* unknown flag */
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 2, 0), o), DCPF_E_INVALID); /* dir */
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 0, 0), o), DCPF_E_INVALID); /* display 0 with down */
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 1, 0) | (1ull << 32), o), DCPF_E_INVALID); /* stray high bits */
    for (int i = 0; i < 4; i++)
        CHECK(!e.sess[i].link.bound);
    /* the SVC function takes the SVC route only */
    r = ext_req(1, 8);
    CHECK_EQ(dcpx_svc_svc(&r, e.v, e.sp, tun_x2(3, 0, 1, 0), 0, 0, o), DCPF_E_INVALID);
    /* named session: the same argument checks */
    CHECK_EQ(ext_op(&e, 2, 8, tun_x2(1, 0, 1, 0), 0, 0, o), DCPF_E_INVALID);
    CHECK_EQ(ext_op(&e, 2, 8, tun_x2(3, 0, 1, 2), 0, 0, o), DCPF_E_INVALID);
    CHECK(!e.sess[1].link.bound);
}

TEST(w2_tunnel_named_session_errors)
{
    struct w2env e;
    u64 o[6];

    w2env_init(&e);
    CHECK_EQ(ext_op(&e, 3, 8, tun_x2(3, 0, 1, 0), 0, 5, o), DCPF_OK);
    CHECK_EQ(o[0], 3);
    CHECK_EQ(o[1], DCPX_LK_VALIDATE);
    CHECK_EQ(o[2], W_PORT3);
    CHECK_EQ(ext_op(&e, 3, 8, tun_x2(3, 0, 1, 0), 0, 5, o), DCPF_E_BUSY); /* already bound */
    e.v[1].dead = true;
    CHECK_EQ(ext_op(&e, 2, 8, tun_x2(3, 0, 1, 0), 0, 5, o), DCPF_E_NO_SESSION);
    e.v[1].dead = false;
    e.v[1].present = false;
    CHECK_EQ(ext_op(&e, 2, 8, tun_x2(3, 0, 1, 0), 0, 5, o), DCPF_E_NO_SESSION);
    e.v[1].present = true;
    e.v[1].attaching = true;
    CHECK_EQ(ext_op(&e, 2, 8, tun_x2(3, 0, 1, 0), 0, 5, o), DCPF_E_NO_SESSION);
    CHECK(!e.sess[1].link.bound);
}

TEST(w2_tunnel_down_unbinds_and_flushes)
{
    struct w2env e;
    struct dcpx_call c = fwd_call(DCPX_PC_ACTIVATE, 0, 0);
    u64 o[6];

    memset(&ans, 0, sizeof ans);
    w2env_init(&e);
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 0, 0), 0, 1, o), DCPF_OK); /* down while unbound: idempotent */
    CHECK_EQ(o[0], 1);
    CHECK_EQ(o[1], DCPX_LK_IDLE);
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 1, 0), 0, 1, o), DCPF_OK);
    e.sess[0].link.posted_any = true; /* a post went out */
    e.sess[0].fwd.on = true;
    dcpx_fwd_push(&e.sess[0].fwd, &c, 2);
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(0, 0, 0, 0), 0, 3, o), DCPF_OK);
    CHECK_EQ(o[0], 1);
    CHECK_EQ(o[1], DCPX_LK_RELEASING);
    CHECK_EQ(ans.n, 1); /* the queued call was answered retcode 1 */
    CHECK_EQ(ans.rc[0], 1);
    CHECK_EQ(e.sess[0].fwd.n, 0);
    /* down from the SVC route (display 0) is invalid; a down with a stray flag too */
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 0, 0), o), DCPF_E_INVALID);
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(0, 0, 0, 1), 0, 3, o), DCPF_E_INVALID);
}

TEST(w2_call_get_and_reply)
{
    struct w2env e;
    struct dcpx_call c = fwd_call(DCPX_PC_SET_DRIVE, 0x55, 0x66);
    u32 w[4] = {1, 2, 3, 4};
    u64 o[6];

    memset(&ans, 0, sizeof ans);
    w2env_init(&e);
    memset(o, 0xee, sizeof o);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_CALL_GET, 0, 0, 0, o), DCPF_OK);
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0); /* nothing queued */
    memcpy(cbuf + 0x40 + 0x20, w, sizeof w);
    e.sess[0].fwd.on = true;
    CHECK_EQ(dcpx_fwd_push(&e.sess[0].fwd, &c, 0), 0);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_CALL_GET, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0ull | ((u64)DCPX_PC_SET_DRIVE << 16) | (1ull << 31));
    CHECK_EQ(o[1], 0x55ull | (0x66ull << 32));
    CHECK_EQ(o[2], 1ull | (2ull << 32));
    CHECK_EQ(o[3] | o[4] | o[5], 0);
    /* another display's queue is its own */
    CHECK_EQ(ext_op(&e, 2, DCPX_OP_DPX_CALL_GET, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0);
    /* reply: wrong tag stale, head tag answers */
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 5 | (0ull << 16), 0, 0, o), DCPF_E_INVALID);
    CHECK_EQ(e.sess[0].fwd.stale, 1);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0 | (0ull << 16), 0x99, 0, o), DCPF_OK);
    CHECK_EQ(ans.n, 1);
    CHECK_EQ(ans.id[0], DCPX_PC_SET_DRIVE);
    CHECK_EQ(ans.rc[0], 0);
    CHECK_EQ(ans.value[0], 0x99);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0, 0, 0, o), DCPF_E_INVALID); /* now empty */
    /* tag above 15 is invalid, nonzero rc is passed on */
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 16, 0, 0, o), DCPF_E_INVALID);
    c = fwd_call(DCPX_PC_SET_RATE, 0, 0);
    CHECK_EQ(dcpx_fwd_push(&e.sess[0].fwd, &c, 0), 1);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 1 | (7ull << 16), 0, 0, o), DCPF_OK);
    CHECK_EQ(ans.rc[1], 7);
}

TEST(w2_activate_reply_rc0_sets_hpd_pending)
{
    struct w2env e;
    struct dcpx_call c = fwd_call(DCPX_PC_ACTIVATE, 0, 0);
    u64 o[6];

    memset(&ans, 0, sizeof ans);
    w2env_init(&e);
    e.sess[0].fwd.on = true;
    dcpx_link_bind(&e.sess[0].link, 3, 0, 0, 0);
    dcpx_fwd_push(&e.sess[0].fwd, &c, 0);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0 | (3ull << 16), 0, 0, o), DCPF_OK); /* rc != 0: no hpd */
    CHECK(!e.sess[0].link.hpd_pending);
    dcpx_fwd_push(&e.sess[0].fwd, &c, 0);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 1 | (0ull << 16), 0, 0, o), DCPF_OK);
    CHECK(e.sess[0].link.hpd_pending);
    CHECK_EQ(e.sess[0].link.hpd_val, 1);
    /* another call's rc 0 reply does not */
    e.sess[0].link.hpd_pending = false;
    c = fwd_call(DCPX_PC_SET_RATE, 0, 0);
    dcpx_fwd_push(&e.sess[0].fwd, &c, 0);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 2 | (0ull << 16), 0, 0, o), DCPF_OK);
    CHECK(!e.sess[0].link.hpd_pending);
}

TEST(w2_probe_gains_bound_and_stage_bits)
{
    struct w2env e;
    u64 o[6], base[6];

    w2env_init(&e);
    CHECK_EQ(ext_op(&e, 1, DCPF_OP_PROBE, 0, 0, 0, base), DCPF_OK);
    CHECK_EQ(base[0], 1); /* unbound: the W1 answer */
    struct dcpx_req r = ext_req(1, DCPF_OP_PROBE);
    CHECK_EQ(dcpx_svc_ext(&r, &e.v[0], o), DCPF_OK);
    CHECK_MEM(o, base, sizeof o);
    dcpx_link_bind(&e.sess[0].link, 3, 0, 0, 0);
    CHECK_EQ(ext_op(&e, 1, DCPF_OP_PROBE, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 1 | DCPX_PROBE_BOUND | ((u64)DCPX_LK_VALIDATE << DCPX_PROBE_STAGE_SHIFT));
    CHECK_EQ(o[1], base[1]); /* x2 / x3 of W1 unchanged */
    CHECK_EQ(o[2], base[2]);
    e.sess[0].link.stage = DCPX_LK_FAILED;
    ext_op(&e, 1, DCPF_OP_PROBE, 0, 0, 0, o);
    CHECK_EQ(o[0], 1 | DCPX_PROBE_BOUND | ((u64)DCPX_LK_FAILED << 8));
    CHECK_EQ(DCPX_PROBE_BOUND, 0x10);
    CHECK_EQ(DCPX_PROBE_STAGE_SHIFT, 8);
    /* STATUS(d) is the display-0 layout since W3 A1 (zeros without a flip core); the other W1 ops go through ext as before */
    e.v[0].msgs = 12;
    CHECK_EQ(ext_op(&e, 1, DCPF_OP_STATUS, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0);
    CHECK_EQ(ext_op(&e, 1, DCPF_OP_MAP, 0, 0, 0, o), DCPF_E_NO_SESSION);
}

/* a post that gets no reply: the link gives up (abandon flag once), and an unbind afterwards still posts displayRelease, then hpd 0 */
TEST(w2_post_timeout_abandon_then_unbind_releases)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    dcpx_link_bind(&l, 3, 0, 0, 0);
    CHECK_EQ(nxt(&l, 0, &w, &h), DCPX_AP_VALIDATE);
    CHECK(!dcpx_link_take_abandon(&l));
    CHECK_EQ(nxt(&l, S1 * 2 - 1, &w, &h), 0); /* inside the ceiling: still outstanding, nothing to abandon */
    CHECK(!dcpx_link_take_abandon(&l));
    CHECK_EQ(l.posted_op, DCPX_AP_VALIDATE);
    CHECK_EQ(nxt(&l, S1 * 2, &w, &h), 0); /* the ceiling: failed */
    CHECK_EQ(l.stage, DCPX_LK_FAILED);
    CHECK_EQ(l.posted_op, 0);
    CHECK(dcpx_link_take_abandon(&l)); /* the glue drops the endpoint's pending command, once */
    CHECK(!dcpx_link_take_abandon(&l));
    CHECK_EQ(dcpx_link_unbind(&l, S1 * 2 + 1), DCPF_OK);
    CHECK_EQ(l.stage, DCPX_LK_RELEASING);
    CHECK_EQ(nxt(&l, S1 * 2 + 2, &w, &h), DCPX_AP_DISPLAY_RELEASE); /* the release is posted, not skipped */
    dcpx_link_on_result(&l, DCPX_AP_DISPLAY_RELEASE, 0, S1 * 2 + 3);
    CHECK_EQ(nxt(&l, S1 * 2 + 4, &w, &h), DCPX_AP_HPD);
    CHECK_EQ(h, 0);
    dcpx_link_on_result(&l, DCPX_AP_HPD, 0, S1 * 2 + 5);
    CHECK(!l.bound);
    CHECK_EQ(l.stage, DCPX_LK_IDLE);
    /* rebind works and starts with validate */
    CHECK_EQ(dcpx_link_bind(&l, 3, 0, 0, S1 * 3), DCPF_OK);
    CHECK_EQ(nxt(&l, S1 * 3, &w, &h), DCPX_AP_VALIDATE);
    /* a release post that times out abandons too */
    CHECK_EQ(dcpx_link_unbind(&l, S1 * 3 + 1), DCPF_OK);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 0, S1 * 3 + 2);
    CHECK_EQ(nxt(&l, S1 * 3 + 3, &w, &h), DCPX_AP_DISPLAY_RELEASE);
    CHECK(!dcpx_link_take_abandon(&l));
    CHECK_EQ(nxt(&l, S1 * 3 + 3 + S1 * 2, &w, &h), 0);
    CHECK(dcpx_link_take_abandon(&l));
}

/* the bound word DP_CLK reads: a live link only, not FAILED, not a dead session */
TEST(w2_link_live_only_when_bound_not_failed_not_dead)
{
    struct dcpx_link l = {0};
    u64 w;
    int h;

    CHECK(!dcpx_link_live(&l, false)); /* idle */
    dcpx_link_bind(&l, 3, 0, 0, 0);
    CHECK(dcpx_link_live(&l, false));
    CHECK(!dcpx_link_live(&l, true)); /* the session died */
    nxt(&l, 0, &w, &h);
    dcpx_link_on_result(&l, DCPX_AP_VALIDATE, 5, 1); /* a failed post fails the link */
    CHECK_EQ(l.stage, DCPX_LK_FAILED);
    CHECK(l.bound);
    CHECK(!dcpx_link_live(&l, false)); /* bound but FAILED: not live */
}

/* ---- W2b: state-answered calls, replies, training verdict, events, release ---- */

static int sess_call(struct dcpx_svc_sess *s, u32 id, u32 v0, u32 v1, struct dcpx_answer *a)
{
    struct dcpx_call c = fwd_call(id, v0, v1);

    memset(a, 0xee, sizeof *a);
    return dcpx_svc_sess_on_call(s, &c, a);
}

/* fwd on: the calls that are not hardware actions are answered here from the session's state */
TEST(w2b_fwd_on_answers_the_rest_from_state)
{
    struct dcpx_svc_sess s;
    struct dcpx_answer a;
    u32 d[4] = {0x11, 0x22, 0x33, 0x44};

    dcpx_svc_sess_init(&s, fwd_answer, NULL);
    s.fwd.on = true;
    dcpx_link_bind(&s.link, 3, 0, DCPX_TUN_FLAG_FWD, 0);
    CHECK_EQ(sess_call(&s, DCPX_PC_SET_LANES, 4, 0, &a), 0);
    CHECK_EQ(a.retcode, 0);
    CHECK_EQ(a.value, 4);
    CHECK_EQ(s.fwd.n, 0); /* not queued */
    CHECK_EQ(sess_call(&s, DCPX_PC_GET_LANES, 0, 0, &a), 0);
    CHECK_EQ(a.value, 4);
    CHECK_EQ(sess_call(&s, DCPX_PC_SET_DS, 1, 0, &a), 0);
    CHECK_EQ(a.retcode, 0);
    CHECK_EQ(sess_call(&s, DCPX_PC_GET_DS, 0, 0, &a), 0);
    CHECK_EQ(a.value, 1);
    memcpy(cbuf + 0x40 + 0x20, d, sizeof d);
    {
        struct dcpx_call c = fwd_call(DCPX_PC_SET_DRIVE, 0, 0);

        memcpy(cbuf + 0x40 + 0x20, d, sizeof d); /* fwd_call cleared the buffer */
        memset(&a, 0xee, sizeof a);
        CHECK_EQ(dcpx_svc_sess_on_call(&s, &c, &a), 0);
        CHECK_EQ(a.retcode, 0);
    }
    CHECK_EQ(sess_call(&s, DCPX_PC_GET_DRIVE, 0, 0, &a), 0);
    CHECK_EQ(a.value, 0x11ull | (0x22ull << 32));
    CHECK_EQ(s.ls.drive[2], 0x33);
    CHECK_EQ(s.ls.drive[3], 0x44);
    CHECK_EQ(sess_call(&s, DCPX_PC_GET_RATE, 0, 0, &a), 0);
    CHECK_EQ(a.value, 0);
    /* ForceHPD asks for hpd 1; lane map and resource are acknowledged; the others as W1 */
    CHECK(!s.link.hpd_pending);
    CHECK_EQ(sess_call(&s, DCPX_PC_FORCE_HPD, 0, 0, &a), 0);
    CHECK_EQ(a.retcode, 0);
    CHECK(s.link.hpd_pending);
    CHECK_EQ(s.link.hpd_val, 1);
    CHECK_EQ(sess_call(&s, DCPX_PC_SET_LANE_MAP, 7, 0, &a), 0);
    CHECK_EQ(a.retcode, 0);
    CHECK_EQ(sess_call(&s, DCPX_PC_GET_LANE_MAP, 0, 0, &a), 0);
    CHECK_EQ(a.value, 0);
    CHECK_EQ(sess_call(&s, DCPX_PC_SET_RESOURCE, 0, 0, &a), 0);
    CHECK_EQ(a.retcode, 0);
    CHECK_EQ(sess_call(&s, DCPX_PC_GET_VDM, 0, 0, &a), 0);
    CHECK_EQ(a.value, 0);
    CHECK_EQ(sess_call(&s, DCPX_PC_GET_MAX_LANES, 0, 0, &a), 0);
    CHECK_EQ(a.value, 4);
    CHECK_EQ(s.cnt.refused, 0);
    CHECK_EQ(s.fwd.n, 0);
}

TEST(w2b_bind_flags_set_fwd_and_clear_the_state)
{
    struct w2env e;
    struct dcpx_answer a;
    u64 o[6];

    w2env_init(&e);
    CHECK_EQ(svc_up(&e, tun_x2(3, 0, 1, 1), o), DCPF_OK); /* display 0, FWD */
    CHECK_EQ(o[0], 1);
    CHECK(e.sess[0].link.fwd);
    CHECK(e.sess[0].fwd.on);
    sess_call(&e.sess[0], DCPX_PC_SET_LANES, 4, 0, &a);
    CHECK_EQ(e.sess[0].ls.lanes, 4);
    /* a bind without FWD: fwd off, state cleared */
    CHECK_EQ(ext_op(&e, 2, 8, tun_x2(2, 0, 1, 0), 0, 5, o), DCPF_OK);
    CHECK(!e.sess[1].link.fwd);
    CHECK(!e.sess[1].fwd.on);
    /* the named op with FWD on a fresh session; a rebind clears the state */
    CHECK_EQ(ext_op(&e, 3, 8, tun_x2(3, 0, 1, 1), 0, 5, o), DCPF_OK);
    CHECK(e.sess[2].fwd.on);
    sess_call(&e.sess[2], DCPX_PC_SET_DS, 1, 0, &a);
    CHECK_EQ(ext_op(&e, 3, 8, tun_x2(0, 0, 0, 0), 0, 6, o), DCPF_OK); /* never posted: idle at once */
    CHECK(!e.sess[2].link.bound);
    CHECK(dcpx_svc_sess_settle(&e.sess[2]));
    CHECK(!e.sess[2].fwd.on);
    CHECK(!dcpx_svc_sess_settle(&e.sess[2])); /* nothing more to settle */
    CHECK_EQ(ext_op(&e, 3, 8, tun_x2(3, 0, 1, 1), 0, 7, o), DCPF_OK);
    CHECK_EQ(e.sess[2].ls.ds, 0);
    /* a down with flags is still invalid */
    CHECK_EQ(ext_op(&e, 3, 8, tun_x2(0, 0, 0, 1), 0, 7, o), DCPF_E_INVALID);
}

/* the reply of a forwarded call changes the state EL2 keeps; the order of the monitor */
TEST(w2b_reply_updates_rate_up_and_activation)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6];
    u64 w;
    int h;

    memset(&ans, 0, sizeof ans);
    w2env_init(&e);
    s = &e.sess[0];
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 1, 1), 0, 0, o), DCPF_OK);
    /* a bound link up to the first call: validate, connect, request, a call */
    nxt(&s->link, 0, &w, &h);
    dcpx_link_on_result(&s->link, DCPX_AP_VALIDATE, 0, 1);
    nxt(&s->link, 2, &w, &h);
    dcpx_link_on_result(&s->link, DCPX_AP_CONNECT_TO, 0, 3);
    nxt(&s->link, 4, &w, &h);
    dcpx_link_on_result(&s->link, DCPX_AP_DISPLAY_REQUEST, 0, 5);
    s->now_us = 100;
    CHECK_EQ(sess_call(s, DCPX_PC_ACTIVATE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0 | (0ull << 16), 0, 1100, o), DCPF_OK);
    CHECK(s->link.activated);
    CHECK_EQ(s->link.t_act_us, 1100);
    CHECK(s->link.hpd_pending);
    CHECK_EQ(nxt(&s->link, 1101, &w, &h), DCPX_AP_HPD); /* hpd(1) is the next post */
    CHECK_EQ(h, 1);
    dcpx_link_on_result(&s->link, DCPX_AP_HPD, 0, 1102);
    /* SetLinkRate 0x1e: GetRate answers it; a rate reply with rc != 0 changes nothing */
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 0x1e, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 1 | (1ull << 16), 0x1e, 1200, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 0);
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 0x1e, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 2 | (0ull << 16), 0x1e, 1300, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 0x1e);
    CHECK_EQ(sess_call(s, DCPX_PC_GET_RATE, 0, 0, &a), 0);
    CHECK_EQ(a.value, 0x1e);
    /* the value is masked to a byte */
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 6, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 3 | (0ull << 16), 0x1234506, 1301, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 6);
    /* DidChange rc 0 with a rate -> up; WillChange rc 0 -> down; DidChange with rate 0 does not raise up */
    CHECK_EQ(sess_call(s, DCPX_PC_DID_CHANGE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 4 | (0ull << 16), 0, 1400, o), DCPF_OK);
    CHECK(s->ls.up);
    CHECK_EQ(sess_call(s, DCPX_PC_WILL_CHANGE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 5 | (0ull << 16), 0, 1500, o), DCPF_OK);
    CHECK(!s->ls.up);
    s->ls.rate = 0;
    CHECK_EQ(sess_call(s, DCPX_PC_DID_CHANGE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 6 | (0ull << 16), 0, 1600, o), DCPF_OK);
    CHECK(!s->ls.up);
    /* Deactivate rc 0 -> down */
    s->ls.up = true;
    CHECK_EQ(sess_call(s, DCPX_PC_DEACTIVATE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 7 | (0ull << 16), 0, 1700, o), DCPF_OK);
    CHECK(!s->ls.up);
}

/* SetLinkRate: the rate is the DCP's own argument (the monitor's on_call: r = dcpx_call_u8(c, 0x10); a->value = r; LK.rate = r), never the value of the
 * guest's reply */
TEST(w2b_set_link_rate_takes_the_dcp_argument_not_the_reply_value)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6];

    memset(&ans, 0, sizeof ans);
    w2env_init(&e);
    s = &e.sess[0];
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 1, 1), 0, 0, o), DCPF_OK);
    /* reply value 0: the rate is still the DCP's 0x1e, and the DCP is answered 0x1e */
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 0x1e, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0 | (0ull << 16), 0, 10, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 0x1e);
    CHECK_EQ(ans.n, 1);
    CHECK_EQ(ans.id[0], DCPX_PC_SET_RATE);
    CHECK_EQ(ans.rc[0], 0);
    CHECK_EQ(ans.value[0], 0x1e);
    /* a different value in the reply does not move it */
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 0x14, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 1 | (0ull << 16), 0x1e, 11, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 0x14);
    CHECK_EQ(ans.value[1], 0x14);
    /* rate 0 (the link went down) is a rate too */
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 2 | (0ull << 16), 0x1e, 12, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 0);
    /* a refused call (rc != 0): nothing recorded, the rc goes back */
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 0x1e, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 3 | (1ull << 16), 0x1e, 13, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 0);
    CHECK_EQ(ans.rc[3], 1);
    /* the byte only: the u8 at +0x10 (a high byte of the word does not count) */
    CHECK_EQ(sess_call(s, DCPX_PC_SET_RATE, 0x0100000a, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 4 | (0ull << 16), 0, 14, o), DCPF_OK);
    CHECK_EQ(s->ls.rate, 0x0a);
    /* DidChange: the DCP is answered retcode 0 and value 0 whatever the guest's value was (W2b review item 5) */
    CHECK_EQ(sess_call(s, DCPX_PC_DID_CHANGE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 5 | (0ull << 16), 0x77, 15, o), DCPF_OK);
    CHECK_EQ(ans.rc[5], 0);
    CHECK_EQ(ans.value[5], 0);
    CHECK(s->ls.up);
}

/* Activate / Deactivate / WillChange / DidChange: the DCP gets retcode (rc ? 1 : 0) and value 0, as the monitor answers (W2b review item 5) */
TEST(w2b_action_replies_are_retcode_0_or_1_and_value_0)
{
    static const unsigned ids[4] = { DCPX_PC_ACTIVATE, DCPX_PC_DEACTIVATE, DCPX_PC_WILL_CHANGE, DCPX_PC_DID_CHANGE };
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6];
    unsigned i, n = 0;

    memset(&ans, 0, sizeof ans);
    w2env_init(&e);
    s = &e.sess[0];
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 1, 1), 0, 0, o), DCPF_OK);
    for (i = 0; i < 4; i++) {
        /* rc 0 with a junk value, then a refused one with rc 0x77 and a junk value */
        CHECK_EQ(sess_call(s, ids[i], 0, 0, &a), DCPX_CALL_DEFER);
        CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, (u64)(2 * i) | (0ull << 16), 0xdead, 10 + n, o), DCPF_OK);
        CHECK_EQ(ans.id[n], ids[i]);
        CHECK_EQ(ans.rc[n], 0);
        CHECK_EQ(ans.value[n], 0);
        n++;
        CHECK_EQ(sess_call(s, ids[i], 0, 0, &a), DCPX_CALL_DEFER);
        CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, (u64)(2 * i + 1) | (0x77ull << 16), 0xbeef, 10 + n, o), DCPF_OK);
        CHECK_EQ(ans.id[n], ids[i]);
        CHECK_EQ(ans.rc[n], 1);
        CHECK_EQ(ans.value[n], 0);
        n++;
    }
}

/* round trip: push time to REPLY time */
TEST(w2b_round_trip_times)
{
    struct dcpx_fwd f;
    struct dcpx_call c = fwd_call(DCPX_PC_ACTIVATE, 0, 0);
    u32 id = 0;

    memset(&ans, 0, sizeof ans);
    dcpx_fwd_init(&f, fwd_answer, NULL);
    CHECK_EQ(f.rt_last_us, 0);
    dcpx_fwd_push(&f, &c, 1000);
    dcpx_fwd_push(&f, &c, 2000);
    dcpx_fwd_push(&f, &c, 2500);
    CHECK_EQ(dcpx_fwd_reply(&f, 0, 0, 0, 1700, &id), DCPF_OK);
    CHECK_EQ(f.rt_last_us, 700);
    CHECK_EQ(f.rt_max_us, 700);
    CHECK_EQ(dcpx_fwd_reply(&f, 1, 0, 0, 2100, &id), DCPF_OK);
    CHECK_EQ(f.rt_last_us, 100);
    CHECK_EQ(f.rt_max_us, 700);
    CHECK_EQ(dcpx_fwd_reply(&f, 2, 0, 0, 3500, &id), DCPF_OK);
    CHECK_EQ(f.rt_last_us, 1000);
    CHECK_EQ(f.rt_max_us, 1000);
    /* a stale reply changes nothing; expire / flush do not count as a round trip */
    CHECK_EQ(dcpx_fwd_reply(&f, 3, 0, 0, 9999, &id), DCPF_E_INVALID);
    CHECK_EQ(f.rt_last_us, 1000);
    dcpx_fwd_push(&f, &c, 4000);
    dcpx_fwd_flush(&f);
    CHECK_EQ(f.rt_last_us, 1000);
    /* a clock that went back does not wrap */
    dcpx_fwd_push(&f, &c, 5000);
    CHECK_EQ(dcpx_fwd_reply(&f, f.q[f.head].tag, 0, 0, 4000, &id), DCPF_OK);
    CHECK_EQ(f.rt_last_us, 0);
}

TEST(w2b_drop_tail_removes_only_the_newest)
{
    struct dcpx_fwd f;
    struct dcpx_fwd_ent e;
    struct dcpx_call a = fwd_call(DCPX_PC_ACTIVATE, 0, 0);
    struct dcpx_call b = fwd_call(DCPX_PC_DEACTIVATE, 0, 0);
    int tag;

    memset(&ans, 0, sizeof ans);
    dcpx_fwd_init(&f, fwd_answer, NULL);
    CHECK(!dcpx_fwd_drop_tail(&f)); /* empty */
    dcpx_fwd_push(&f, &a, 1);
    CHECK_EQ(dcpx_fwd_push(&f, &b, 2), 1);
    CHECK(dcpx_fwd_drop_tail(&f));
    CHECK_EQ(f.n, 1);
    CHECK_EQ(f.dropped, 1);
    CHECK(dcpx_fwd_get(&f, &e));
    CHECK_EQ(e.id, DCPX_PC_ACTIVATE); /* the head stays */
    CHECK_EQ(ans.n, 0); /* nothing is answered: the caller answered the call itself */
    tag = dcpx_fwd_push(&f, &b, 3);
    CHECK_EQ(tag, 1); /* the dropped tag is free again */
    CHECK(dcpx_fwd_drop_tail(&f));
    CHECK(dcpx_fwd_drop_tail(&f));
    CHECK_EQ(f.n, 0);
    CHECK(!dcpx_fwd_drop_tail(&f));
}

/* ---- training verdict ---- */

/* a bound FWD link in stage LINKING, rate and up as asked */
static void to_linking(struct w2env *e, bool up_rate)
{
    struct dcpx_svc_sess *s = &e->sess[0];
    u64 o[6], w;
    int h;

    w2env_init(e);
    CHECK_EQ(ext_op(e, 1, 8, tun_x2(3, 0, 1, 1), 0, 0, o), DCPF_OK);
    nxt(&s->link, 0, &w, &h);
    dcpx_link_on_result(&s->link, DCPX_AP_VALIDATE, 0, 1);
    nxt(&s->link, 2, &w, &h);
    dcpx_link_on_result(&s->link, DCPX_AP_CONNECT_TO, 0, 3);
    nxt(&s->link, 4, &w, &h);
    dcpx_link_on_result(&s->link, DCPX_AP_DISPLAY_REQUEST, 0, 5);
    dcpx_link_on_call(&s->link, DCPX_PC_GET_VDM, 6);
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    if (up_rate) {
        s->ls.rate = 0x1e;
        s->ls.up = true;
    }
}

TEST(w3a0_syslog_counts_the_sdp_error_in_any_stage)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    const char *l = "[DCPEXT0] peDCP_H17GSCD.cpp:18687: ERROR! Invalid SDP base channel index (65535) or max channels (0), check edt";

    to_linking(&e, true);
    s = &e.sess[0];
    CHECK_EQ(s->ls.sdp_err, 0);
    s->now_us = 777;
    dcpx_svc_sess_on_syslog(s, l);
    CHECK_EQ(s->ls.sdp_err, 1);
    CHECK_EQ(s->ls.sdp_first_us, 777);
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING); /* it is no verdict */
    s->link.stage = DCPX_LK_LINKED;
    s->now_us = 900;
    for (u32 i = 0; i < 100; i++)
        dcpx_svc_sess_on_syslog(s, l);
    CHECK_EQ(s->ls.sdp_err, 101);
    CHECK_EQ(s->ls.sdp_first_us, 777);
    dcpx_svc_sess_on_syslog(s, "something else");
    CHECK_EQ(s->ls.sdp_err, 101);
    s->link.bound = false; /* an unbound session counts nothing */
    dcpx_svc_sess_on_syslog(s, l);
    CHECK_EQ(s->ls.sdp_err, 101);
}

TEST(w2b_syslog_hpd_asserted_with_up_and_rate_is_linked)
{
    struct w2env e;
    struct dcpx_svc_sess *s;

    to_linking(&e, true);
    s = &e.sess[0];
    dcpx_svc_sess_on_syslog(s, "dcpdptx: noise");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    s->now_us = 4242;
    dcpx_svc_sess_on_syslog(s, "[dcpdptx] 12.5 display HPD asserted.");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKED);
    CHECK(s->ls.train_by_hpd);
    CHECK(!s->ls.train_seen);
    CHECK_EQ(s->ls.t_linked_us, 4242);
}

TEST(w2b_syslog_hpd_asserted_without_rate_or_up_stays_linking)
{
    struct w2env e;
    struct dcpx_svc_sess *s;

    to_linking(&e, false);
    s = &e.sess[0];
    dcpx_svc_sess_on_syslog(s, "display HPD asserted");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    s->ls.rate = 0x1e; /* a rate without up */
    dcpx_svc_sess_on_syslog(s, "display HPD asserted");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    s->ls.rate = 0;
    s->ls.up = true; /* up without a rate */
    dcpx_svc_sess_on_syslog(s, "display HPD asserted");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    CHECK(!s->ls.train_by_hpd);
}

TEST(w2b_syslog_link_training_ret)
{
    struct w2env e;
    struct dcpx_svc_sess *s;

    to_linking(&e, false);
    s = &e.sess[0];
    s->now_us = 77;
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x0");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKED);
    CHECK(s->ls.train_seen);
    CHECK_EQ(s->ls.train_ret, 0);
    CHECK(!s->ls.train_by_hpd);
    CHECK_EQ(s->ls.t_linked_us, 77);
    to_linking(&e, true);
    s = &e.sess[0];
    dcpx_svc_sess_on_syslog(s, "xx Link training ret=0x3 trailing");
    CHECK_EQ(s->link.stage, DCPX_LK_FAILED);
    CHECK_EQ(s->link.fail, DCPX_LF_TRAIN);
    CHECK_STR(dcpx_link_fail_name(s->link.fail), "training");
    CHECK_EQ(s->ls.train_ret, 3);
    CHECK(s->ls.train_seen);
    /* upper case and a long value, a line without digits */
    to_linking(&e, false);
    s = &e.sess[0];
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    CHECK(!s->ls.train_seen);
    dcpx_svc_sess_on_syslog(s, "Link training ret=0xzz");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    dcpx_svc_sess_on_syslog(s, "Link training ret=0xFFFFFFFF9");
    CHECK_EQ(s->link.stage, DCPX_LK_FAILED);
    CHECK_EQ(s->ls.train_ret, 0xffffffffu);
}

TEST(w2b_syslog_is_ignored_unless_bound_and_linking)
{
    struct w2env e;
    struct dcpx_svc_sess *s;

    w2env_init(&e);
    s = &e.sess[0];
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x0"); /* unbound */
    CHECK_EQ(s->link.stage, DCPX_LK_IDLE);
    CHECK(!s->ls.train_seen);
    to_linking(&e, true);
    s = &e.sess[0];
    s->link.stage = DCPX_LK_REQUEST; /* not yet linking */
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x0");
    CHECK_EQ(s->link.stage, DCPX_LK_REQUEST);
    s->link.stage = DCPX_LK_LINKED; /* already decided */
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x5");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKED);
    s->link.stage = DCPX_LK_FAILED;
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x0");
    CHECK_EQ(s->link.stage, DCPX_LK_FAILED);
    dcpx_svc_sess_on_syslog(s, NULL); /* no crash */
    /* a line that is not NUL-terminated inside the scan bound is looked at no further than 256 bytes */
    {
        char big[512];

        memset(big, 'x', sizeof big - 1);
        big[sizeof big - 1] = 0;
        memcpy(big + 300, "Link training ret=0x0", 22);
        to_linking(&e, true);
        dcpx_svc_sess_on_syslog(&e.sess[0], big);
        CHECK_EQ(e.sess[0].link.stage, DCPX_LK_LINKING);
    }
}

TEST(w2b_no_verdict_five_seconds_after_activate_fails_training)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6], w;
    int h;

    to_linking(&e, true);
    s = &e.sess[0];
    CHECK_EQ(sess_call(s, DCPX_PC_ACTIVATE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0, 0, 10 * S1, o), DCPF_OK);
    CHECK_EQ(nxt(&s->link, 10 * S1 + 1, &w, &h), DCPX_AP_HPD);
    dcpx_link_on_result(&s->link, DCPX_AP_HPD, 0, 10 * S1 + 2);
    CHECK_EQ(nxt(&s->link, 10 * S1 + 5 * S1, &w, &h), 0); /* exactly 5 s: still inside */
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    CHECK_EQ(nxt(&s->link, 10 * S1 + 5 * S1 + 1, &w, &h), 0);
    CHECK_EQ(s->link.stage, DCPX_LK_FAILED);
    CHECK_EQ(s->link.fail, DCPX_LF_TRAIN);
    /* without an Activate there is no training ceiling */
    to_linking(&e, true);
    s = &e.sess[0];
    CHECK_EQ(nxt(&s->link, 100 * S1, &w, &h), 0);
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    /* an Activate answered rc != 0 does not start it either */
    CHECK_EQ(sess_call(s, DCPX_PC_ACTIVATE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0 | (1ull << 16), 0, 1000, o), DCPF_OK);
    CHECK(!s->link.activated);
    CHECK_EQ(nxt(&s->link, 100 * S1, &w, &h), 0);
    CHECK_EQ(s->link.stage, DCPX_LK_LINKING);
    /* a verdict inside the 5 s wins */
    to_linking(&e, true);
    s = &e.sess[0];
    sess_call(s, DCPX_PC_ACTIVATE, 0, 0, &a);
    ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0, 0, 20 * S1, o);
    dcpx_svc_sess_on_syslog(s, "display HPD asserted");
    CHECK_EQ(s->link.stage, DCPX_LK_LINKED);
    CHECK_EQ(nxt(&s->link, 20 * S1 + 9 * S1, &w, &h), DCPX_AP_HPD); /* the hpd post is still due in LINKED */
    CHECK_EQ(s->link.stage, DCPX_LK_LINKED);
}

TEST(w2b_training_failure_by_syslog_abandons_an_outstanding_post)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6], w;
    int h;

    to_linking(&e, true);
    s = &e.sess[0];
    sess_call(s, DCPX_PC_ACTIVATE, 0, 0, &a);
    ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0, 0, 100, o);
    CHECK_EQ(nxt(&s->link, 101, &w, &h), DCPX_AP_HPD); /* outstanding */
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x7");
    CHECK_EQ(s->link.stage, DCPX_LK_FAILED);
    CHECK(dcpx_link_take_abandon(&s->link));
    CHECK(!dcpx_link_take_abandon(&s->link));
    /* nothing outstanding: no abandon */
    to_linking(&e, true);
    s = &e.sess[0];
    dcpx_svc_sess_on_syslog(s, "Link training ret=0x7");
    CHECK(!dcpx_link_take_abandon(&s->link));
}

/* ---- events ---- */

TEST(w2b_take_events_push_and_stage_once)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;

    to_linking(&e, true);
    s = &e.sess[0];
    CHECK_EQ(dcpx_svc_sess_take_events(s) & DCPX_EV_PUSHED, 0); /* nothing pushed since the bind */
    CHECK_EQ(dcpx_svc_sess_take_events(s), 0);
    sess_call(s, DCPX_PC_ACTIVATE, 0, 0, &a);
    CHECK_EQ(dcpx_svc_sess_take_events(s), DCPX_EV_PUSHED);
    CHECK_EQ(dcpx_svc_sess_take_events(s), 0); /* cleared by the take */
    sess_call(s, DCPX_PC_GET_VDM, 0, 0, &a); /* an answered call is no event */
    CHECK_EQ(dcpx_svc_sess_take_events(s), 0);
    dcpx_svc_sess_on_syslog(s, "display HPD asserted");
    CHECK_EQ(dcpx_svc_sess_take_events(s), DCPX_EV_STAGE);
    CHECK_EQ(dcpx_svc_sess_take_events(s), 0);
    sess_call(s, DCPX_PC_DEACTIVATE, 0, 0, &a);
    dcpx_svc_sess_on_syslog(s, "x"); /* both at once: a push and a stage change */
    s->link.stage = DCPX_LK_RELEASING;
    CHECK_EQ(dcpx_svc_sess_take_events(s), DCPX_EV_PUSHED | DCPX_EV_STAGE);
    /* a bind raises nothing by itself */
    {
        u64 o[6];

        w2env_init(&e);
        CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 1, 1), 0, 0, o), DCPF_OK);
        CHECK_EQ(dcpx_svc_sess_take_events(&e.sess[0]), 0);
    }
}

/* ---- release with FWD ---- */

/* a bound FWD link that has posted everything of the bring-up and is unbound with the two release posts due */
static void fwd_release_start(struct w2env *e, u64 t)
{
    struct dcpx_svc_sess *s = &e->sess[0];
    u64 o[6], w;
    int h;

    to_linking(e, true);
    CHECK_EQ(ext_op(e, 1, 8, tun_x2(0, 0, 0, 0), 0, t, o), DCPF_OK);
    CHECK_EQ(o[1], DCPX_LK_RELEASING);
    CHECK(s->fwd.on); /* FWD stays on while releasing */
    CHECK_EQ(nxt(&s->link, t + 1, &w, &h), DCPX_AP_DISPLAY_RELEASE);
    dcpx_link_on_result(&s->link, DCPX_AP_DISPLAY_RELEASE, 0, t + 2);
    CHECK_EQ(nxt(&s->link, t + 3, &w, &h), DCPX_AP_HPD);
    CHECK_EQ(h, 0);
}

TEST(w2b_fwd_release_waits_for_the_deactivate)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6], w;
    int h;

    fwd_release_start(&e, 1000);
    s = &e.sess[0];
    /* the DCP's Deactivate arrives after displayRelease and is forwarded, not refused */
    CHECK_EQ(sess_call(s, DCPX_PC_DEACTIVATE, 0, 0, &a), DCPX_CALL_DEFER);
    CHECK_EQ(s->fwd.n, 1);
    dcpx_link_on_result(&s->link, DCPX_AP_HPD, 0, 1010); /* the second release post is done */
    CHECK_EQ(s->link.stage, DCPX_LK_RELEASING); /* still holding */
    CHECK(s->link.bound);
    CHECK_EQ(nxt(&s->link, 1011, &w, &h), 0);
    CHECK(!dcpx_svc_sess_settle(s)); /* still bound: nothing to settle */
    CHECK(s->fwd.on);
    /* the guest replies the Deactivate: idle on the next visit, fwd off at the settle */
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0, 0, 1500, o), DCPF_OK);
    CHECK(s->link.deact_done);
    CHECK_EQ(nxt(&s->link, 1501, &w, &h), 0);
    CHECK_EQ(s->link.stage, DCPX_LK_IDLE);
    CHECK(!s->link.bound);
    CHECK(dcpx_svc_sess_settle(s));
    CHECK(!s->fwd.on);
}

TEST(w2b_fwd_release_ends_when_the_deactivate_came_before_the_posts_were_done)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6];

    fwd_release_start(&e, 1000);
    s = &e.sess[0];
    sess_call(s, DCPX_PC_DEACTIVATE, 0, 0, &a);
    CHECK_EQ(ext_op(&e, 1, DCPX_OP_DPX_REPLY, 0, 0, 1005, o), DCPF_OK);
    CHECK(s->link.deact_done);
    dcpx_link_on_result(&s->link, DCPX_AP_HPD, 0, 1010);
    CHECK_EQ(s->link.stage, DCPX_LK_IDLE); /* nothing left to wait for */
    CHECK(dcpx_svc_sess_settle(s));
}

TEST(w2b_fwd_release_ceiling_two_seconds_after_the_last_post)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 w;
    int h;
    unsigned ans0;

    memset(&ans, 0, sizeof ans);
    fwd_release_start(&e, 1000);
    s = &e.sess[0];
    sess_call(s, DCPX_PC_DEACTIVATE, 0, 0, &a); /* queued, never replied */
    sess_call(s, DCPX_PC_WILL_CHANGE, 0, 0, &a);
    dcpx_link_on_result(&s->link, DCPX_AP_HPD, 0, 5000);
    CHECK_EQ(nxt(&s->link, 5000 + DCPX_LINK_DEACT_US - 1, &w, &h), 0);
    CHECK_EQ(s->link.stage, DCPX_LK_RELEASING);
    CHECK_EQ(DCPX_LINK_DEACT_US, 2 * S1);
    CHECK_EQ(nxt(&s->link, 5000 + DCPX_LINK_DEACT_US, &w, &h), 0);
    CHECK_EQ(s->link.stage, DCPX_LK_IDLE);
    ans0 = ans.n;
    CHECK(dcpx_svc_sess_settle(s)); /* the rest of the queue is answered retcode 1 */
    CHECK_EQ(ans.n, ans0 + 2);
    CHECK_EQ(ans.rc[ans0], 1);
    CHECK_EQ(ans.rc[ans0 + 1], 1);
    CHECK_EQ(s->fwd.n, 0);
    CHECK(!s->fwd.on);
    CHECK_EQ(s->fwd.flushed, 2);
    /* a rebind works */
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 1, 1), 0, 9 * S1, (u64[6]){0}), DCPF_OK);
    CHECK(s->fwd.on);
}

TEST(w2b_release_without_fwd_is_as_w2)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    struct dcpx_answer a;
    u64 o[6], w;
    int h;

    w2env_init(&e);
    s = &e.sess[0];
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(3, 0, 1, 0), 0, 0, o), DCPF_OK);
    s->link.posted_any = true;
    s->fwd.on = true; /* a hand-set queue: the unbind flushes it at once, as in W2 */
    sess_call(s, DCPX_PC_ACTIVATE, 0, 0, &a);
    CHECK_EQ(s->fwd.n, 1);
    memset(&ans, 0, sizeof ans);
    CHECK_EQ(ext_op(&e, 1, 8, tun_x2(0, 0, 0, 0), 0, 1, o), DCPF_OK);
    CHECK_EQ(s->fwd.n, 0);
    CHECK_EQ(ans.n, 1);
    CHECK_EQ(nxt(&s->link, 2, &w, &h), DCPX_AP_DISPLAY_RELEASE);
    dcpx_link_on_result(&s->link, DCPX_AP_DISPLAY_RELEASE, 0, 3);
    nxt(&s->link, 4, &w, &h);
    dcpx_link_on_result(&s->link, DCPX_AP_HPD, 0, 5);
    CHECK_EQ(s->link.stage, DCPX_LK_IDLE); /* no wait for a Deactivate without FWD */
    CHECK(dcpx_svc_sess_settle(s)); /* the hand-set fwd.on is dropped */
}

TEST(w2b_fwd_release_post_timeouts_still_reach_the_deactivate_wait)
{
    struct w2env e;
    struct dcpx_svc_sess *s;
    u64 w;
    int h;

    to_linking(&e, true);
    s = &e.sess[0];
    {
        u64 o[6];

        CHECK_EQ(ext_op(&e, 1, 8, tun_x2(0, 0, 0, 0), 0, 100, o), DCPF_OK);
    }
    CHECK_EQ(nxt(&s->link, 101, &w, &h), DCPX_AP_DISPLAY_RELEASE);
    CHECK_EQ(nxt(&s->link, 101 + 2 * S1, &w, &h), 0); /* its reply never comes */
    CHECK(dcpx_link_take_abandon(&s->link));
    CHECK_EQ(nxt(&s->link, 101 + 2 * S1 + 1, &w, &h), DCPX_AP_HPD);
    CHECK_EQ(nxt(&s->link, 101 + 4 * S1 + 1, &w, &h), 0); /* ... nor this one */
    CHECK_EQ(s->link.stage, DCPX_LK_RELEASING); /* the second step ended: the Deactivate wait runs */
    CHECK_EQ(s->link.release_step, 2);
    CHECK_EQ(nxt(&s->link, 101 + 4 * S1 + 1 + 2 * S1, &w, &h), 0);
    CHECK_EQ(s->link.stage, DCPX_LK_IDLE);
}

/* ---- W2c: the mode machine ---- */

static void mm_st32(u8 *p, u32 v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (u8)(v >> (8 * i));
}

struct mm_lists {
    u8 tm[12 + 3 * 24], cm[12 + 24];
    struct dcpx_mm_in in;
    u8 rx[32];
};

static void mm_entry(u8 *e, u32 valid, u32 w, u32 h, u32 fps)
{
    memset(e, 0, 24);
    mm_st32(e, valid);
    mm_st32(e + 4, w);
    mm_st32(e + 8, h);
    mm_st32(e + 12, fps);
}

static void mm_color(u8 *e, u32 valid, u32 w1, u32 w2, u32 enc, u32 bits)
{
    memset(e, 0, 24);
    mm_st32(e, valid);
    mm_st32(e + 4, w1);
    mm_st32(e + 8, w2);
    mm_st32(e + 12, enc);
    mm_st32(e + 16, bits);
}

static void mm_lists(struct mm_lists *L, bool with_1080)
{
    memset(L, 0, sizeof *L);
    mm_st32(L->tm + 8, 3);
    mm_entry(L->tm + 12, 1, 3840, 2160, 60u << 16);
    mm_entry(L->tm + 36, 1, with_1080 ? 1920 : 2560, with_1080 ? 1080 : 1440, 60u << 16);
    mm_entry(L->tm + 60, 1, 1920, 1080, 30u << 16);
    mm_st32(L->cm + 8, 1);
    mm_color(L->cm + 12, 1, 1, 1, 1, 0x20); /* RGB candidate: enc 1, 8 bpc SDR */
    L->rx[0] = DCPZC_OP_GET_HPD;
    L->rx[8] = 1;
    L->in.rx = L->rx;
    L->in.rx_len = 24;
    L->in.tm = L->tm;
    L->in.tm_len = sizeof L->tm;
    L->in.cm = L->cm;
    L->in.cm_len = sizeof L->cm;
}

static void mm_linked(struct dcpx_link *l)
{
    memset(l, 0, sizeof *l);
    l->bound = true;
    l->stage = DCPX_LK_LINKED;
}

static u32 mm_nxt(struct dcpx_mode_m *m, u64 t, u8 *body, u32 *blen)
{
    return dcpx_mm_next(m, t, body, blen);
}

/* drive the machine up to (and including) the result of the post at stage `upto`; returns the stage afterwards */
static void mm_step(struct dcpx_mode_m *m, struct mm_lists *L, u32 op, u64 t)
{
    u8 b[DCPX_MODE_BODY];
    u32 n;

    CHECK_EQ(mm_nxt(m, t, b, &n), op);
    dcpx_mm_on_result(m, op, 0, t, &L->in);
}

TEST(w2c_mm_happy_path_order_and_set_mode_on_the_power_reply)
{
    struct dcpx_mode_m m;
    struct dcpx_link l;
    struct mm_lists L;
    u8 b[DCPX_MODE_BODY];
    u32 n;
    u64 t = 1000;

    mm_linked(&l);
    mm_lists(&L, true);
    memset(&m, 0, sizeof m);
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, t), DCPF_OK);
    CHECK_EQ(m.stage, DCPX_MM_HPD);
    CHECK_EQ(mm_nxt(&m, t, b, &n), DCPZC_OP_GET_HPD);
    CHECK_EQ(n, 0);
    CHECK_EQ(mm_nxt(&m, t + 1, b, &n), 0); /* one post at a time */
    dcpx_mm_on_result(&m, DCPZC_OP_GET_HPD, 0, t + 10, &L.in);
    CHECK_EQ(m.hpd, 1);
    CHECK_EQ(m.stage, DCPX_MM_TIMING);
    mm_step(&m, &L, DCPZC_OP_GET_TIMING, t + 20);
    CHECK_EQ(m.stage, DCPX_MM_COLOR);
    mm_step(&m, &L, DCPZC_OP_GET_COLOR, t + 30);
    CHECK_EQ(m.stage, DCPX_MM_POWER);
    CHECK_EQ(m.picked, 1);
    CHECK_EQ(mm_nxt(&m, t + 40, b, &n), DCPZC_OP_SET_POWER);
    CHECK_EQ(n, 4);
    CHECK_EQ(b[0], 1);
    CHECK_EQ(b[1] | b[2] | b[3], 0);
    /* before the reply nothing is posted, however long it takes (within the ceiling) */
    CHECK_EQ(mm_nxt(&m, t + 40 + 1500000, b, &n), 0);
    dcpx_mm_on_result(&m, DCPZC_OP_SET_POWER, 0, t + 1600000, &L.in);
    /* SET_MODE is posted at the very time of the SET_POWER reply: no settle delay */
    CHECK_EQ(mm_nxt(&m, t + 1600000, b, &n), DCPZC_OP_SET_MODE);
    CHECK_EQ(n, DCPX_MODE_BODY);
    CHECK_MEM(b, L.tm + 36, 24);
    CHECK_MEM(b + 24, L.cm + 12, 24);
    dcpx_mm_on_result(&m, DCPZC_OP_SET_MODE, 0, t + 1700000, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_SET);
    CHECK_EQ(m.t_set_us, t + 1700000);
    CHECK_EQ(m.nposts, 5);
    CHECK_EQ(mm_nxt(&m, t + 1700001, b, &n), 0);
    CHECK(!dcpx_mm_take_abandon(&m));
}

TEST(w2c_mm_every_step_has_a_2s_ceiling_naming_the_stage)
{
    static const u32 ops[] = {DCPZC_OP_GET_HPD, DCPZC_OP_GET_TIMING, DCPZC_OP_GET_COLOR, DCPZC_OP_SET_POWER, DCPZC_OP_SET_MODE};
    static const u32 stg[] = {DCPX_MM_HPD, DCPX_MM_TIMING, DCPX_MM_COLOR, DCPX_MM_POWER, DCPX_MM_MODE};

    for (int k = 0; k < 5; k++) {
        struct dcpx_mode_m m;
        struct dcpx_link l;
        struct mm_lists L;
        u8 b[DCPX_MODE_BODY];
        u32 n;
        u64 t = 5000;

        mm_linked(&l);
        mm_lists(&L, true);
        memset(&m, 0, sizeof m);
        CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, t), DCPF_OK);
        for (int j = 0; j < k; j++)
            mm_step(&m, &L, ops[j], t);
        CHECK_EQ(mm_nxt(&m, t, b, &n), ops[k]);
        CHECK_EQ(mm_nxt(&m, t + DCPX_MM_POST_US - 1, b, &n), 0);
        CHECK_EQ(m.stage, stg[k]); /* still waiting */
        CHECK_EQ(mm_nxt(&m, t + DCPX_MM_POST_US, b, &n), 0);
        CHECK_EQ(m.stage, DCPX_MM_FAILED);
        CHECK_EQ(m.fail_stage, stg[k]);
        CHECK_EQ(m.why, DCPX_MW_TIMEOUT);
        CHECK(dcpx_mm_take_abandon(&m));
        CHECK(!dcpx_mm_take_abandon(&m));
        CHECK_EQ(mm_nxt(&m, t + 3 * DCPX_MM_POST_US, b, &n), 0); /* nothing more is posted */
        CHECK_EQ(strcmp(dcpx_mm_stage_name(m.fail_stage), dcpx_mm_stage_name(stg[k])), 0);
        CHECK_EQ(strcmp(dcpx_mm_why_name(m.why), "timeout"), 0);
    }
}

TEST(w2c_mm_a_failed_post_names_the_step)
{
    struct dcpx_mode_m m;
    struct dcpx_link l;
    struct mm_lists L;
    u8 b[DCPX_MODE_BODY];
    u32 n;

    mm_linked(&l);
    mm_lists(&L, true);
    memset(&m, 0, sizeof m);
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0);
    mm_step(&m, &L, DCPZC_OP_GET_HPD, 1);
    mm_step(&m, &L, DCPZC_OP_GET_TIMING, 2);
    mm_step(&m, &L, DCPZC_OP_GET_COLOR, 3);
    CHECK_EQ(mm_nxt(&m, 4, b, &n), DCPZC_OP_SET_POWER);
    dcpx_mm_on_result(&m, DCPZC_OP_SET_MODE, 0, 5, &L.in); /* another op: ignored */
    CHECK_EQ(m.stage, DCPX_MM_POWER);
    dcpx_mm_on_result(&m, DCPZC_OP_SET_POWER, 7, 5, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_FAILED);
    CHECK_EQ(m.fail_stage, DCPX_MM_POWER);
    CHECK_EQ(m.why, DCPX_MW_RC);
    CHECK_EQ(m.rc, 7);
    CHECK_EQ(mm_nxt(&m, 6, b, &n), 0); /* SET_MODE is not posted after a failed SET_POWER */
    /* a bad GET_HPD reply */
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 10);
    CHECK_EQ(mm_nxt(&m, 10, b, &n), DCPZC_OP_GET_HPD);
    L.in.rx_len = 19;
    dcpx_mm_on_result(&m, DCPZC_OP_GET_HPD, 0, 11, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_FAILED);
    CHECK_EQ(m.why, DCPX_MW_BAD_REPLY);
    CHECK_EQ(m.fail_stage, DCPX_MM_HPD);
}

TEST(w2c_mm_no_1080p60_fails_and_invents_nothing)
{
    struct dcpx_mode_m m;
    struct dcpx_link l;
    struct mm_lists L;
    u8 b[DCPX_MODE_BODY];
    u32 n;

    mm_linked(&l);
    mm_lists(&L, false);
    memset(&m, 0, sizeof m);
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0);
    mm_step(&m, &L, DCPZC_OP_GET_HPD, 1);
    mm_step(&m, &L, DCPZC_OP_GET_TIMING, 2);
    CHECK_EQ(mm_nxt(&m, 3, b, &n), DCPZC_OP_GET_COLOR);
    dcpx_mm_on_result(&m, DCPZC_OP_GET_COLOR, 0, 3, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_FAILED);
    CHECK_EQ(m.why, DCPX_MW_NO_MODE);
    CHECK_EQ(m.fail_stage, DCPX_MM_COLOR);
    CHECK_EQ(mm_nxt(&m, 4, b, &n), 0); /* neither SET_POWER nor SET_MODE */
    CHECK_EQ(m.nposts, 3);
    /* an empty list is the same */
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 10);
    mm_step(&m, &L, DCPZC_OP_GET_HPD, 10);
    mm_step(&m, &L, DCPZC_OP_GET_TIMING, 10);
    CHECK_EQ(mm_nxt(&m, 10, b, &n), DCPZC_OP_GET_COLOR);
    L.in.tm_len = 0;
    dcpx_mm_on_result(&m, DCPZC_OP_GET_COLOR, 0, 10, &L.in);
    CHECK_EQ(m.why, DCPX_MW_NO_MODE);
}

/* W3 colour fix 2: the real 19-entry XDR A list of run tb5-dp-w3-g1b (words {valid,w1,w2,enc,bits}); entry 0 = enc 3 (YCbCr444), entries 3-6 = enc 1 at 8 bpc */
TEST(w3_color_pick_takes_the_rgb_entry_not_the_first)
{
    static const u32 L19[19][4] = {
        {1, 1, 3, 0x20}, {3, 2, 4, 0x30}, {3, 2, 4, 0x30}, {1, 1, 1, 0x20}, {1, 1, 1, 0x20}, {1, 1, 1, 0x20}, {1, 1, 1, 0x20},
        {3, 2, 1, 0x28}, {3, 1, 1, 0x28}, {1, 1, 1, 0x28}, {1, 2, 1, 0x28}, {1, 2, 1, 0x28}, {3, 2, 1, 0x28}, {3, 1, 1, 0x28},
        {1, 1, 1, 0x28}, {1, 2, 1, 0x30}, {1, 2, 1, 0x30}, {3, 2, 1, 0x30}, {3, 2, 1, 0x30},
    };
    u8 tm[12 + 24], cm[12 + 19 * 24], body[DCPX_MODE_BODY], mbody[DCPX_MODE_BODY];
    u32 picked = 9, i;

    memset(tm, 0, sizeof tm);
    mm_st32(tm + 8, 1);
    mm_entry(tm + 12, 1, 1920, 1080, 60u << 16);
    memset(cm, 0, sizeof cm);
    mm_st32(cm + 8, 19);
    for (i = 0; i < 19; i++)
        mm_color(cm + 12 + 24 * i, 1, L19[i][0], L19[i][1], L19[i][2], L19[i][3]);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 1920, 1080, 60, body, &picked), 0);
    CHECK_EQ(picked, 0); /* the timing index */
    CHECK_MEM(body, tm + 12, 24);
    CHECK_MEM(body + 24, cm + 12 + 24 * 3, 24); /* colour entry 3 */
    /* the monitor's pick is unchanged: the first valid entry */
    CHECK_EQ(dcpx_pick_mode(tm, sizeof tm, cm, sizeof cm, 1920, 1080, 60, mbody, &picked), 0);
    CHECK_MEM(mbody + 24, cm + 12, 24);
}

/* W3 native pick: SET_MODE with w = h = 0 asks for the monitor's own best mode within a refresh cap: the biggest valid entry (by area) whose refresh is not above hz
 * (+0.5 Hz), the one closest to hz among equals; the machine then reports the picked entry's w, h and hz, never the zeros it was asked with */
TEST(w3_native_pick_takes_the_biggest_mode_within_the_refresh_cap)
{
    u8 tm[12 + 7 * 24], cm[12 + 24], body[DCPX_MODE_BODY];
    u32 picked = 99;

    memset(tm, 0, sizeof tm);
    mm_st32(tm + 8, 7);
    mm_entry(tm + 12, 1, 5120, 2880, 120u << 16);     /* over the cap */
    mm_entry(tm + 36, 1, 5120, 2880, 0x3bf0a8);       /* 59.94 */
    mm_entry(tm + 60, 1, 5120, 2880, 60u << 16);      /* the pick: 56 MiB fits one 64 MiB slot; biggest, closest to 60 */
    mm_entry(tm + 84, 0, 6016, 3384, 60u << 16);      /* not valid */
    mm_entry(tm + 108, 1, 3840, 2160, 60u << 16);
    mm_entry(tm + 132, 1, 1920, 1080, 60u << 16);
    mm_entry(tm + 156, 1, 5120, 2880, 30u << 16);
    memset(cm, 0, sizeof cm);
    mm_st32(cm + 8, 1);
    mm_color(cm + 12, 1, 1, 1, 1, 0x20);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 0, 0, 60, body, &picked), 0);
    CHECK_EQ(picked, 2);
    CHECK_MEM(body, tm + 60, 24);
    /* a cap below every entry picks nothing; w or h alone is still not a request */
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 0, 0, 20, body, NULL), 3);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 0, 1080, 60, body, NULL), 3);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 0, 60, body, NULL), 3);
}

/* the native pick's area bound (DCPX_NATIVE_MAX_PX = 5120 x 2880, what one slot maps and what the hardware runs proved): a valid entry above it is never the
 * pick, even when it is the monitor's biggest; an entry at the bound is; 4K stays a candidate below it */
TEST(w3_native_pick_skips_modes_above_the_area_bound)
{
    u8 tm[12 + 3 * 24], cm[12 + 24], body[DCPX_MODE_BODY];
    u32 picked = 99;

    CHECK_EQ(DCPX_NATIVE_MAX_PX, 5120u * 2880u);
    memset(tm, 0, sizeof tm);
    mm_st32(tm + 8, 3);
    mm_entry(tm + 12, 1, 6016, 3384, 60u << 16);      /* biggest, valid, above the bound */
    mm_entry(tm + 36, 1, 3840, 2160, 60u << 16);
    mm_entry(tm + 60, 1, 5120, 2880, 60u << 16);      /* at the bound */
    memset(cm, 0, sizeof cm);
    mm_st32(cm + 8, 1);
    mm_color(cm + 12, 1, 1, 1, 1, 0x20);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 0, 0, 60, body, &picked), 0);
    CHECK_EQ(picked, 2);
    mm_entry(tm + 60, 0, 5120, 2880, 60u << 16);      /* the entry at the bound goes invalid: 4K is the pick, never the 6K entry */
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 0, 0, 60, body, &picked), 0);
    CHECK_EQ(picked, 1);
}

/* MODE120: the guest's SET_MODE hz picks the refresh of the sink's list. The list is the XDR's as logged by run tb5-dp-w3 (idx 16 60.000, 24 59.999, 26 120.041,
 * then 59.940 / 50 / 47.999 / 47.952 and 33 120.000), padded with other sizes: the EDID's preferred 120 timing (1903.24 MHz = 120.042 Hz) is idx 26 */
TEST(w3_guest_pick_120_takes_the_edid_preferred_entry_and_60_the_first_60)
{
    u8 tm[12 + 34 * 24], cm[12 + 24], body[DCPX_MODE_BODY];
    u32 picked = 99, i;

    memset(tm, 0, sizeof tm);
    mm_st32(tm + 8, 34);
    for (i = 0; i < 34; i++)
        mm_entry(tm + 12 + 24 * i, 1, 3840, 2160, 60u << 16);
    mm_entry(tm + 12 + 24 * 16, 1, 5120, 2880, 60u << 16);
    mm_entry(tm + 12 + 24 * 24, 1, 5120, 2880, (u32)(59.999 * 65536));
    mm_entry(tm + 12 + 24 * 26, 1, 5120, 2880, (u32)(120.041 * 65536));
    mm_entry(tm + 12 + 24 * 27, 1, 5120, 2880, (u32)(59.94 * 65536));
    mm_entry(tm + 12 + 24 * 28, 1, 5120, 2880, 50u << 16);
    mm_entry(tm + 12 + 24 * 29, 1, 5120, 2880, (u32)(47.999 * 65536));
    mm_entry(tm + 12 + 24 * 30, 1, 5120, 2880, (u32)(47.952 * 65536));
    mm_entry(tm + 12 + 24 * 33, 1, 5120, 2880, 120u << 16);
    memset(cm, 0, sizeof cm);
    mm_st32(cm + 8, 1);
    mm_color(cm + 12, 1, 1, 1, 1, 0x20);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 2880, 120, body, &picked), 0);
    CHECK_EQ(picked, 26);
    CHECK_MEM(body, tm + 12 + 24 * 26, 24);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 2880, 60, body, &picked), 0);
    CHECK_EQ(picked, 16);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 2880, 50, body, &picked), 0);
    CHECK_EQ(picked, 28);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 2880, 48, body, &picked), 0);
    CHECK_EQ(picked, 29); /* 47.999 is closer than 47.952 by more than the tie */
    /* a refresh the list does not have, or a size it does not have, is refused: no mode is invented */
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 2880, 100, body, NULL), 3);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 2880, 144, body, NULL), 3);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 2560, 1440, 120, body, NULL), 3);
    /* the native (default) request is not changed by it: cap 60 never takes a 120 entry */
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 0, 0, 60, body, &picked), 0);
    CHECK_EQ(picked, 16);
}

TEST(w3_native_request_starts_the_machine_and_ends_with_the_picked_size)
{
    struct dcpx_mode_m m;
    struct dcpx_link l;
    struct mm_lists L;
    u8 b[DCPX_MODE_BODY];
    u32 n;

    mm_linked(&l);
    mm_lists(&L, true);
    memset(&m, 0, sizeof m);
    CHECK_EQ(dcpx_mm_start(&m, &l, 0, 0, 60, 0, 0), DCPF_OK);
    CHECK_EQ(dcpx_mm_start(&m, &l, 0, 0, 60, 0, 0), DCPF_E_BUSY);
    mm_step(&m, &L, DCPZC_OP_GET_HPD, 1);
    mm_step(&m, &L, DCPZC_OP_GET_TIMING, 2);
    CHECK_EQ(mm_nxt(&m, 3, b, &n), DCPZC_OP_GET_COLOR);
    dcpx_mm_on_result(&m, DCPZC_OP_GET_COLOR, 0, 3, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_POWER);
    CHECK_EQ(m.w, 3840); /* mm_lists: 3840x2160@60 is the biggest */
    CHECK_EQ(m.h, 2160);
    CHECK_EQ(m.hz, 60);
    memset(&m, 0, sizeof m);
    CHECK_EQ(dcpx_mm_start(&m, &l, 0, 0, 0, 0, 0), DCPF_E_INVALID); /* the cap is needed */
}

TEST(w3_color_pick_without_rgb_fails_and_never_invents)
{
    u8 tm[12 + 24], cm[12 + 3 * 24], body[DCPX_MODE_BODY];
    struct dcpx_mode_m m;
    struct dcpx_link l;
    struct mm_lists L;
    u8 b[DCPX_MODE_BODY];
    u32 n;

    memset(tm, 0, sizeof tm);
    mm_st32(tm + 8, 1);
    mm_entry(tm + 12, 1, 1920, 1080, 60u << 16);
    memset(cm, 0, sizeof cm);
    mm_st32(cm + 8, 3);
    mm_color(cm + 12, 1, 1, 1, 3, 0x20);
    mm_color(cm + 12 + 24, 1, 1, 1, 0, 0x20); /* enc 0 is not the candidate */
    mm_color(cm + 12 + 48, 1, 3, 2, 1, 0x30); /* enc 1 but 12 bpc PQ */
    memset(body, 0xaa, sizeof body);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 1920, 1080, 60, body, NULL), 2);
    CHECK_EQ(body[0], 0xaa);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, 12, 1920, 1080, 60, body, NULL), 2);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, 0, cm, sizeof cm, 1920, 1080, 60, body, NULL), 1);
    /* the machine fails with no-rgb */
    mm_linked(&l);
    mm_lists(&L, true);
    L.in.cm = cm;
    L.in.cm_len = sizeof cm;
    memset(&m, 0, sizeof m);
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0);
    mm_step(&m, &L, DCPZC_OP_GET_HPD, 1);
    mm_step(&m, &L, DCPZC_OP_GET_TIMING, 2);
    CHECK_EQ(mm_nxt(&m, 3, b, &n), DCPZC_OP_GET_COLOR);
    dcpx_mm_on_result(&m, DCPZC_OP_GET_COLOR, 0, 3, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_FAILED);
    CHECK_EQ(m.why, DCPX_MW_NO_RGB);
    CHECK_EQ(strcmp(dcpx_mm_why_name(m.why), "no-rgb"), 0);
}

TEST(w2c_mm_hpd_value_is_logged_only_unless_asked)
{
    struct dcpx_mode_m m;
    struct dcpx_link l;
    struct mm_lists L;
    u8 b[DCPX_MODE_BODY];
    u32 n;

    mm_linked(&l);
    mm_lists(&L, true);
    L.rx[8] = 0; /* "AP not ready yet" (HW): the lists decide */
    memset(&m, 0, sizeof m);
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0);
    CHECK_EQ(mm_nxt(&m, 0, b, &n), DCPZC_OP_GET_HPD);
    dcpx_mm_on_result(&m, DCPZC_OP_GET_HPD, 0, 1, &L.in);
    CHECK_EQ(m.hpd, 0);
    CHECK_EQ(m.stage, DCPX_MM_TIMING);
    /* with NEED_HPD the machine stops */
    memset(&m, 0, sizeof m);
    dcpx_mm_start(&m, &l, 1920, 1080, 60, DCPX_MM_F_NEED_HPD, 5);
    CHECK_EQ(mm_nxt(&m, 5, b, &n), DCPZC_OP_GET_HPD);
    dcpx_mm_on_result(&m, DCPZC_OP_GET_HPD, 0, 6, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_FAILED);
    CHECK_EQ(m.why, DCPX_MW_HPD0);
    CHECK_EQ(m.fail_stage, DCPX_MM_HPD);
    CHECK_EQ(mm_nxt(&m, 7, b, &n), 0);
}

TEST(w2c_mm_start_rules)
{
    struct dcpx_mode_m m;
    struct dcpx_link l;
    u8 b[DCPX_MODE_BODY];
    u32 n;

    memset(&m, 0, sizeof m);
    memset(&l, 0, sizeof l);
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0), DCPF_E_NO_PIPE); /* not bound */
    l.bound = true;
    for (u32 st = DCPX_LK_IDLE; st <= DCPX_LK_FAILED; st++) {
        l.stage = st;
        if (st != DCPX_LK_LINKED)
            CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0), DCPF_E_NO_PIPE);
    }
    mm_linked(&l);
    CHECK_EQ(dcpx_mm_start(&m, &l, 0, 1080, 60, 0, 0), DCPF_E_INVALID);
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 0, 0, 0), DCPF_E_INVALID);
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 2, 0), DCPF_E_INVALID);
    CHECK_EQ(m.stage, DCPX_MM_IDLE);
    CHECK_EQ(mm_nxt(&m, 0, b, &n), 0); /* idle posts nothing */
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0), DCPF_OK);
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 1), DCPF_E_BUSY); /* second start while running */
    CHECK_EQ(mm_nxt(&m, 1, b, &n), DCPZC_OP_GET_HPD);
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 2), DCPF_E_BUSY);
}

TEST(w2c_mm_unbind_abandons_and_a_retrain_re_enters)
{
    struct dcpx_mode_m m;
    struct dcpx_link l;
    struct mm_lists L;
    u8 b[DCPX_MODE_BODY];
    u32 n;

    mm_linked(&l);
    mm_lists(&L, true);
    memset(&m, 0, sizeof m);
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 0);
    mm_step(&m, &L, DCPZC_OP_GET_HPD, 1);
    CHECK_EQ(mm_nxt(&m, 2, b, &n), DCPZC_OP_GET_TIMING);
    dcpx_mm_sync(&m, &l, false); /* still LINKED: no effect */
    CHECK_EQ(m.stage, DCPX_MM_TIMING);
    l.stage = DCPX_LK_RELEASING; /* unbind */
    dcpx_mm_sync(&m, &l, false);
    CHECK_EQ(m.stage, DCPX_MM_IDLE);
    CHECK(dcpx_mm_take_abandon(&m)); /* the post was outstanding */
    CHECK(!dcpx_mm_busy(&m));
    dcpx_mm_on_result(&m, DCPZC_OP_GET_TIMING, 0, 3, &L.in); /* a late result is ignored */
    CHECK_EQ(m.stage, DCPX_MM_IDLE);
    CHECK_EQ(mm_nxt(&m, 3, b, &n), 0);
    /* nothing outstanding: no abandon */
    l.stage = DCPX_LK_LINKED;
    dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 10);
    dcpx_mm_sync(&m, &l, true); /* the session died */
    CHECK_EQ(m.stage, DCPX_MM_IDLE);
    CHECK(!dcpx_mm_take_abandon(&m));
    /* re-entry after a link re-train, also from the finished state */
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 20), DCPF_OK);
    mm_step(&m, &L, DCPZC_OP_GET_HPD, 20);
    mm_step(&m, &L, DCPZC_OP_GET_TIMING, 20);
    mm_step(&m, &L, DCPZC_OP_GET_COLOR, 20);
    mm_step(&m, &L, DCPZC_OP_SET_POWER, 20);
    mm_step(&m, &L, DCPZC_OP_SET_MODE, 21);
    CHECK_EQ(m.stage, DCPX_MM_SET);
    l.stage = DCPX_LK_LINKING; /* re-train */
    dcpx_mm_sync(&m, &l, false);
    CHECK_EQ(m.stage, DCPX_MM_IDLE);
    CHECK(!dcpx_mm_take_abandon(&m));
    l.stage = DCPX_LK_LINKED;
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 30), DCPF_OK);
    CHECK_EQ(m.nposts, 0);
    CHECK_EQ(mm_nxt(&m, 30, b, &n), DCPZC_OP_GET_HPD);
    /* a FAILED machine restarts too, and sync leaves it as it is */
    dcpx_mm_on_result(&m, DCPZC_OP_GET_HPD, 3, 31, &L.in);
    CHECK_EQ(m.stage, DCPX_MM_FAILED);
    dcpx_mm_sync(&m, &l, true);
    CHECK_EQ(m.stage, DCPX_MM_FAILED);
    CHECK_EQ(dcpx_mm_start(&m, &l, 1920, 1080, 60, 0, 40), DCPF_OK);
}

/* ---- W3 A1: ABI numbers and the pure answers ---- */

TEST(w3_abi_numbers)
{
    CHECK_EQ(DCPX_OP_MODES, 12);
    CHECK_EQ(DCPX_OP_SET_MODE, 13);
    CHECK_EQ(DCPX_OP_DISPLAY_EV, 14);
    CHECK_EQ(DCPX_PROBE_FLIP, 0x20);
    CHECK_EQ(DCPX_PROBE_HOME, 0x40);
    CHECK_EQ(DCPX_HOME_SLOT, 7);
    CHECK_EQ(DCPF_SLOTS, 8);
}

TEST(w3_probe_bits_and_mode_words)
{
    struct dcpx_svc_view v = {.present = true, .attach_rc = 0, .step = 9, .pipes = 1};
    struct dcpx_req r = ext_req(2, DCPF_OP_PROBE);
    u64 o[6];

    /* attached only: nothing of the link / mode */
    CHECK_EQ(dcpx_svc_ext(&r, &v, o), DCPF_OK);
    CHECK_EQ(o[0], 1);
    /* LINKED, no mode: bits 0 + 1, no FLIP even when the glue says ok */
    v.linked = true;
    v.flip_ok = true;
    v.home = true;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 3);
    CHECK_EQ(o[2], 0);
    /* mode SET: bits 0..2, x2 hz, x3 w / h, FLIP only with flip_ok, HOME only with home */
    v.modeset = true;
    v.width = 1920;
    v.height = 1080;
    v.hz = 60;
    v.flip_ok = false;
    v.home = false;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 7);
    CHECK_EQ(o[1] >> 32, 60);
    CHECK_EQ(o[2], 1920ull | (1080ull << 32));
    v.flip_ok = true;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 7 | DCPX_PROBE_FLIP);
    v.home = true;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 7 | DCPX_PROBE_FLIP | DCPX_PROBE_HOME);
    /* dead: only bit 3, never FLIP / HOME */
    v.dead = true;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[0], 8);
    v.dead = false;
    /* x4 / x5 */
    v.mm_stage = DCPX_MM_SET;
    v.mm_why = DCPX_MW_NO_MODE;
    v.mm_rc = -3;
    v.mm_picked = 8;
    v.n_timings = 51;
    v.n_colors = 5;
    v.mode_gen = 2;
    dcpx_svc_ext(&r, &v, o);
    CHECK_EQ(o[3], (u64)DCPX_MM_SET | ((u64)DCPX_MW_NO_MODE << 8) | (0xfdull << 16) | (8ull << 24) | (51ull << 32) | (5ull << 48));
    CHECK_EQ(o[4], 8ull | (7ull << 8) | (2ull << 32));
    CHECK_EQ(o[5], 0);
}

static const u8 *w3_tm(struct mm_lists *L, struct dcpx_svc_view *v)
{
    mm_lists(L, true);
    mm_st32(L->tm + 12 + 16, 0xaaaa5555u); /* entry 0 raw words 4 / 5 */
    mm_st32(L->tm + 12 + 20, 0x12345678u);
    v->tm = L->tm;
    v->tm_len = sizeof L->tm;
    v->n_timings = dcpx_mode_count(L->tm, sizeof L->tm);
    return L->tm;
}

TEST(w3_modes_index_bounds_and_decode)
{
    struct mm_lists L;
    struct dcpx_svc_view v = good_view();
    struct dcpx_svc_sess s;
    struct dcpx_req r = ext_req(1, DCPX_OP_MODES);
    u64 o[6];

    dcpx_svc_sess_init(&s, NULL, NULL);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_E_NO_PIPE); /* the lists were not read */
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
    w3_tm(&L, &v);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 3840ull | (2160ull << 32));
    CHECK_EQ(o[1], (60ull << 16) | (1ull << 32));
    CHECK_EQ(o[2], 0xaaaa5555ull | (0x12345678ull << 32));
    CHECK_EQ(o[3], 3);
    CHECK_EQ(o[4] | o[5], 0);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 1, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 1920ull | (1080ull << 32));
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 2, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[1], (30ull << 16) | (1ull << 32));
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 3, 0, 0, o), DCPF_E_INVALID);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 1ull << 32, 0, 0, o), DCPF_E_INVALID);
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
    /* a stated count above the bytes present is capped by the bytes */
    mm_st32(L.tm + 8, 100);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 2, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[3], 3);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 3, 0, 0, o), DCPF_E_INVALID);
    /* an absent session has no pipe */
    v.present = false;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_E_NO_PIPE);
    /* op 12 on display 0 is not the pure core's: decode gives FLIP (dcp_flip_hvc refuses it) */
    struct dcpx_req r0;
    CHECK_EQ(dcpx_svc_decode(DCPX_OP_MODES, &r0), DCPX_ROUTE_FLIP);
}

TEST(w3_edid_chunk_serves_the_kept_bytes_and_nothing_else)
{
    u8 ed[640]; /* 5 blocks of synthetic bytes: no monitor data */
    struct dcpx_svc_view v = good_view();
    struct dcpx_svc_sess s;
    struct dcpx_req r = ext_req(1, DCPX_OP_EDID_CHUNK);
    u64 o[6];
    u8 got[640];

    for (u32 i = 0; i < sizeof ed; i++)
        ed[i] = (u8)(i * 7 + 3);
    dcpx_svc_sess_init(&s, NULL, NULL);
    CHECK_EQ(DCPX_OP_EDID_CHUNK, 15);
    /* none: no bytes kept (an image without the lab switch), then kept but with a bad sum, then a bad length */
    memset(o, 0xee, sizeof o);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_OK);
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
    v.edid = ed;
    v.edid_len = sizeof ed;
    v.edid_ok = false;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0] | o[1] | o[5], 0);
    v.edid_ok = true;
    v.edid_len = 100;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0);
    v.edid_len = 0;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0);
    /* all chunks: 640 / 40 = 16 whole chunks; reassembled bytes equal the source */
    v.edid_len = sizeof ed;
    for (u32 c = 0; c < 16; c++) {
        CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, c, 0, 0, o), DCPF_OK);
        CHECK_EQ(o[0], 1ull | ((u64)sizeof ed << 16));
        for (u32 i = 0; i < 40; i++)
            got[c * 40 + i] = (u8)(o[1 + i / 8] >> (8 * (i % 8)));
    }
    CHECK_EQ(memcmp(got, ed, sizeof ed), 0);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 16, 0, 0, o), DCPF_E_INVALID); /* past the end */
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 1ull << 32, 0, 0, o), DCPF_E_INVALID);
    /* the last chunk is partial: 384 bytes = 9 whole chunks and 24 bytes, padded with zeros */
    v.edid_len = 384;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 9, 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 1ull | (384ull << 16));
    CHECK_EQ((u8)(o[3]), ed[360 + 16]);
    CHECK_EQ((u8)(o[3] >> 56), ed[360 + 23]);
    CHECK_EQ(o[4] | o[5], 0);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 10, 0, 0, o), DCPF_E_INVALID);
    /* the op exists on displays 1..4 only; display 0 routes to the flip core, which refuses it */
    struct dcpx_req r0;
    CHECK_EQ(dcpx_svc_decode(DCPX_OP_EDID_CHUNK, &r0), DCPX_ROUTE_FLIP);
}

static u64 w3_mode_x2(u32 w, u32 h, u32 hz)
{
    return (u64)w | ((u64)h << 16) | ((u64)hz << 32);
}

TEST(w3_native_set_mode_decide_accepts_w_h_zero_with_a_cap_only)
{
    struct dcpx_svc_view v = good_view();
    u32 act = 9, w, h, hz;

    v.linked = true;
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(0, 0, 60), &act, &w, &h, &hz), DCPF_OK);
    CHECK_EQ(act, 1);
    CHECK_EQ(w | h, 0);
    CHECK_EQ(hz, 60);
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(0, 1080, 60), &act, &w, &h, &hz), DCPF_E_INVALID);
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(1920, 0, 60), &act, &w, &h, &hz), DCPF_E_INVALID);
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(0, 0, 0), &act, &w, &h, &hz), DCPF_E_INVALID);
}

/* a SET_MODE from 60 to 120 on a display that is MODESET at 5120x2880@60 starts the machine; the same mode again is "already set" */
TEST(w3_set_mode_120_on_a_60_display_starts_and_the_same_mode_does_not)
{
    struct dcpx_svc_view v = good_view();
    u32 act = 9, w, h, hz;

    v.linked = true;
    v.modeset = true;
    v.mm_stage = DCPX_MM_SET;
    v.width = 5120;
    v.height = 2880;
    v.hz = 60;
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(5120, 2880, 120), &act, &w, &h, &hz), DCPF_OK);
    CHECK(act == 1 && w == 5120 && h == 2880 && hz == 120);
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(5120, 2880, 60), &act, &w, &h, &hz), DCPF_OK);
    CHECK_EQ(act, 0);
    v.hz = 120;
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(5120, 2880, 120), &act, &w, &h, &hz), DCPF_OK);
    CHECK_EQ(act, 0);
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(5120, 2880, 60), &act, &w, &h, &hz), DCPF_OK);
    CHECK_EQ(act, 1);
}

TEST(w3_set_mode_decisions)
{
    struct dcpx_svc_view v = good_view();
    struct dcpx_svc_sess s;
    struct dcpx_req r = ext_req(1, DCPX_OP_SET_MODE);
    u64 o[6];
    u32 act, w, h, hz;

    dcpx_svc_sess_init(&s, NULL, NULL);
    /* not LINKED */
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_E_NO_PIPE);
    v.linked = true;
    /* bad arguments before everything else */
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(0, 1080, 60), 0, 0, o), DCPF_E_INVALID);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 0, 60), 0, 0, o), DCPF_E_INVALID);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 0), 0, 0, o), DCPF_E_INVALID);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60) | (1ull << 48), 0, 0, o), DCPF_E_INVALID);
    /* LINKED without a mode: start */
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 1);
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, w3_mode_x2(1920, 1080, 60), &act, &w, &h, &hz), DCPF_OK);
    CHECK(act == 1 && w == 1920 && h == 1080 && hz == 60);
    /* a failed machine: start again */
    v.mm_stage = DCPX_MM_FAILED;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 1);
    /* the machine runs (any step): busy */
    for (u32 st = DCPX_MM_HPD; st <= DCPX_MM_MODE; st++) {
        v.mm_stage = st;
        CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_E_BUSY);
        CHECK_EQ(o[0], 0);
    }
    /* SET: the same mode is already, another one starts */
    v.mm_stage = DCPX_MM_SET;
    v.modeset = true;
    v.width = 1920;
    v.height = 1080;
    v.hz = 60;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(3840, 2160, 60), 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 1);
    /* a swap in flight: busy (already is still already) */
    v.swap_busy = true;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(3840, 2160, 60), 0, 0, o), DCPF_E_BUSY);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0);
    /* dead / absent: no pipe */
    v.dead = true;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_E_NO_PIPE);
    v.dead = false;
    v.present = false;
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, w3_mode_x2(1920, 1080, 60), 0, 0, o), DCPF_E_NO_PIPE);
    /* op 13 on display 0 is the flip core's to refuse */
    struct dcpx_req r0;
    CHECK_EQ(dcpx_svc_decode(DCPX_OP_SET_MODE, &r0), DCPX_ROUTE_FLIP);
}

TEST(w3_display_ev_word)
{
    u32 mask = 0, armed = 0;
    u64 o[6];

    CHECK_EQ(dcpx_svc_display_ev(&mask, &armed, 0, o), DCPF_OK);
    CHECK_EQ(o[0], 0);
    CHECK_EQ(armed, 0);
    dcpx_dev_note(&mask, 1);
    dcpx_dev_note(&mask, 3);
    dcpx_dev_note(&mask, 0); /* not a display of the set */
    dcpx_dev_note(&mask, 5);
    CHECK_EQ(mask, (1u << 1) | (1u << 3));
    CHECK_EQ(dcpx_svc_display_ev(&mask, &armed, 1, o), DCPF_OK);
    CHECK_EQ(o[0], (1u << 1) | (1u << 3)); /* taken ... */
    CHECK_EQ(o[1], 1);
    CHECK_EQ(armed, 1);
    CHECK_EQ(mask, 0); /* ... and cleared */
    CHECK_EQ(dcpx_svc_display_ev(&mask, &armed, 0, o), DCPF_OK); /* disarm */
    CHECK_EQ(armed, 0);
    CHECK_EQ(dcpx_svc_display_ev(&mask, &armed, 2, o), DCPF_E_INVALID);
    CHECK_EQ(armed, 0); /* a refused call changes nothing */
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
    CHECK_EQ(dcpx_dev_take(&mask), 0);
    /* op 14 on d >= 1 is INVALID through ext2 */
    struct dcpx_svc_view v = good_view();
    struct dcpx_svc_sess s;
    struct dcpx_req r = ext_req(1, DCPX_OP_DISPLAY_EV);
    dcpx_svc_sess_init(&s, NULL, NULL);
    CHECK_EQ(dcpx_svc_ext2(&r, &v, &s, 0, 0, 0, o), DCPF_E_INVALID);
}

/* ---- W3 A2: slots and the map job ---- */

TEST(home_stride_rules)
{
    u32 st = 99;

    CHECK_EQ(dcpx_home_stride(1920, 0, &st), DCPF_OK);
    CHECK_EQ(st, 7680);
    CHECK_EQ(dcpx_home_stride(1366, 0, &st), DCPF_OK); /* 5464 -> 5504 */
    CHECK_EQ(st, 5504);
    CHECK_EQ(dcpx_home_stride(1920, 7680, &st), DCPF_OK);
    CHECK_EQ(st, 7680);
    CHECK_EQ(dcpx_home_stride(1920, 8192, &st), DCPF_OK); /* wider than w * 4 */
    CHECK_EQ(st, 8192);
    st = 99;
    CHECK_EQ(dcpx_home_stride(1920, 7616, &st), DCPF_E_INVALID); /* below w * 4 */
    CHECK_EQ(dcpx_home_stride(1920, 7700, &st), DCPF_E_INVALID); /* not a multiple of 64 */
    CHECK_EQ(dcpx_home_stride(1920, 1ull << 32, &st), DCPF_E_INVALID);
    CHECK_EQ(dcpx_home_stride(0, 0, &st), DCPF_E_INVALID);
    CHECK_EQ(dcpx_home_stride(0x40000000u, 0, &st), DCPF_E_INVALID); /* w * 4 overflows u32 */
    CHECK_EQ(st, 99);                                                  /* a refusal leaves it */
    CHECK(dcpx_home_fits(1920, 1080, 7680, 7680ull * 1080 + 0));
    CHECK(!dcpx_home_fits(1920, 1080, 7680, 7680ull * 1080 - 0x4000));
    CHECK(!dcpx_home_fits(1920, 0, 7680, 0x100000));
    CHECK(!dcpx_home_fits(1920, 1080, 0, 0x1000000));
}

static bool gram_all(u64 pa, u64 len)
{
    return pa >= GRAM_BASE && len <= 0x100000000ull && pa - GRAM_BASE <= 0x100000000ull - len;
}

static bool gram_none(u64 pa, u64 len)
{
    (void)pa;
    (void)len;
    return false;
}

TEST(slot_admit_rules)
{
    static struct dcpx_hide_plan hp;
    struct dcpx_range el2[] = {{GRAM_BASE + 0x40000000ull, 0x2000000}};
    struct dcpx_map_rule m = {.win_base = GRAM_BASE, .win_len = 0x100000000ull, .hide = &hp, .el2 = el2, .nel2 = 1};
    struct dcpx_slots s;
    u64 iova = 0, a = GRAM_BASE + 0x10000000;
    u32 pages = 0;

    memset(&hp, 0, sizeof hp);
    hp.ok = true;
    hp.ntbl = 1;
    hp.tbl[0].pa = GRAM_BASE + 0x20000000ull;
    memset(&s, 0, sizeof s);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, a, 0x100000, gram_all, &iova, &pages), DCPF_OK);
    CHECK_EQ(iova, DCPF_IOVA_BASE);
    CHECK_EQ(pages, 0x100000 / PGSZ);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 7, a, 507 * PGSZ /* a 1080p BGRA8 surface */, gram_all, &iova, &pages), DCPF_OK);
    CHECK_EQ(iova, DCPF_IOVA_BASE + 7 * DCPF_SLOT_SPAN);
    CHECK_EQ(pages, 507);
    /* exactly 64 MiB is the largest (W3 5K: two leaf tables per slot) */
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 1, a, 64ull << 20, gram_all, &iova, &pages), DCPF_OK);
    CHECK_EQ(pages, DCPF_MAX_PAGES);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 1, a, (64ull << 20) + PGSZ, gram_all, &iova, &pages), DCPF_E_INVALID);
    /* invalid */
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 8, a, 0x4000, gram_all, &iova, &pages), DCPF_E_INVALID);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, a, 0, gram_all, &iova, &pages), DCPF_E_INVALID);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, a + 0x1000, 0x4000, gram_all, &iova, &pages), DCPF_E_INVALID); /* unaligned pa */
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, a, 0x5000, gram_all, &iova, &pages), DCPF_E_INVALID);          /* unaligned len */
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, ~0ull - 0x3fff, 0x8000, gram_all, &iova, &pages), DCPF_E_INVALID); /* wraps */
    /* denied: EL2 range, hide-plan table page, outside the window, not guest RAM, no callback */
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, GRAM_BASE + 0x40000000ull + 0x1000000, 0x4000, gram_all, &iova, &pages), DCPF_E_DENIED);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, GRAM_BASE + 0x20000000ull, 0x4000, gram_all, &iova, &pages), DCPF_E_DENIED);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, GRAM_BASE - 0x4000, 0x4000, gram_all, &iova, &pages), DCPF_E_DENIED);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, a, 0x4000, gram_none, &iova, &pages), DCPF_E_DENIED);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, a, 0x4000, NULL, &iova, &pages), DCPF_E_DENIED);
    /* a refusal writes no outputs */
    iova = 5;
    pages = 6;
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 0, a, 0x4000, gram_none, &iova, &pages), DCPF_E_DENIED);
    CHECK_EQ(iova, 5);
    CHECK_EQ(pages, 6);
    /* an admitted slot is busy; releasing frees it */
    dcpx_slot_commit(&s, 2, a, 0x100000);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 2, a + 0x100000, 0x4000, gram_all, &iova, &pages), DCPF_E_BUSY);
    dcpx_slot_release(&s, 2);
    CHECK_EQ(dcpx_slot_admit(&m, &s, NULL, 2, a + 0x100000, 0x4000, gram_all, &iova, &pages), DCPF_OK);
    /* with a flip core a mapped slot is busy too */
    struct dcpf f;
    dcpf_init(&f, 0, 1920, 1080, 7680);
    dcpf_map_done(&f, 3, a, 0x4000);
    CHECK_EQ(dcpx_slot_admit(&m, &s, &f, 3, a + 0x100000, 0x4000, gram_all, &iova, &pages), DCPF_E_BUSY);
    CHECK_EQ(dcpx_slot_admit(&m, &s, &f, 4, a + 0x100000, 0x4000, gram_all, &iova, &pages), DCPF_OK);
    CHECK_EQ(iova, DCPF_IOVA_BASE + 4 * DCPF_SLOT_SPAN);
}

TEST(slot_bound_is_the_admitted_ranges)
{
    struct dcpx_slots s;
    u64 a = GRAM_BASE + 0x10000000, b = GRAM_BASE + 0x20000000;

    memset(&s, 0, sizeof s);
    CHECK(!dcpx_slot_bound(&s, a, 0x4000)); /* nothing admitted */
    dcpx_slot_commit(&s, 0, a, 0x100000);
    dcpx_slot_commit(&s, 7, b, 0x80000);
    CHECK(dcpx_slot_bound(&s, a, 0x100000));
    CHECK(dcpx_slot_bound(&s, a + 0x4000, 0x4000));
    CHECK(dcpx_slot_bound(&s, a + 0xfc000, 0x4000)); /* the last page */
    CHECK(dcpx_slot_bound(&s, b, 0x80000));
    CHECK(!dcpx_slot_bound(&s, a + 0xfc000, 0x8000)); /* runs past */
    CHECK(!dcpx_slot_bound(&s, a - 0x4000, 0x8000));  /* starts before */
    CHECK(!dcpx_slot_bound(&s, a, 0));
    CHECK(!dcpx_slot_bound(&s, a, 0x200000));         /* across the gap to b: not one range */
    CHECK(!dcpx_slot_bound(&s, ~0ull - 0x3fff, 0x8000)); /* wrap */
    CHECK(!dcpx_slot_bound(&s, a + 0x100000, 0x4000));
    dcpx_slot_release(&s, 0);
    CHECK(!dcpx_slot_bound(&s, a, 0x4000));
    CHECK(dcpx_slot_bound(&s, b, 0x4000));
    dcpx_slot_release(&s, 9); /* out of range: ignored */
    dcpx_slot_commit(&s, 9, a, 0x4000);
    CHECK(!dcpx_slot_bound(&s, a, 0x4000));
}

TEST(slot_unmap_and_show_rules)
{
    struct dcpx_slots s;
    u64 a = GRAM_BASE + 0x10000000;

    memset(&s, 0, sizeof s);
    CHECK_EQ(dcpx_slot_unmap_check(&s, 0, true, false), DCPF_E_INVALID); /* not admitted */
    CHECK_EQ(dcpx_slot_unmap_check(&s, 8, true, false), DCPF_E_INVALID);
    dcpx_slot_commit(&s, 0, a, 0x4000);
    CHECK_EQ(dcpx_slot_unmap_check(&s, 0, false, false), DCPF_OK); /* a normal slot is not held by the link */
    dcpx_slot_commit(&s, DCPX_HOME_SLOT, a + 0x100000, 0x4000);
    CHECK_EQ(dcpx_slot_unmap_check(&s, DCPX_HOME_SLOT, false, false), DCPF_E_BUSY); /* the DCP may scan it */
    CHECK_EQ(dcpx_slot_unmap_check(&s, DCPX_HOME_SLOT, true, false), DCPF_OK);      /* link idle */
    CHECK_EQ(dcpx_slot_unmap_check(&s, DCPX_HOME_SLOT, false, true), DCPF_OK);      /* session dead */
    /* SHOW */
    CHECK_EQ(dcpx_slot_show_check(&s, DCPF_SLOT_GOP), DCPF_E_NO_SESSION); /* home not mapped yet */
    CHECK_EQ(dcpx_slot_show_check(&s, 0), DCPF_E_NO_SESSION);             /* any slot: no home, no show */
    s.home = true;
    CHECK_EQ(dcpx_slot_show_check(&s, DCPF_SLOT_GOP), DCPF_OK);
    CHECK_EQ(dcpx_slot_show_check(&s, 0), DCPF_OK);
    CHECK_EQ(dcpx_slot_show_check(&s, 1), DCPF_E_INVALID); /* not admitted */
    CHECK_EQ(dcpx_slot_show_check(&s, 8), DCPF_E_INVALID);
    CHECK_EQ(dcpx_slot_show_check(&s, 0xfe), DCPF_E_INVALID);
}

/* a fake pair of DARTs: dart-dcpext and dart-dispext page tables in host memory, driven through dcpzc_* */
#define FD_NPAGES 64
#define FD_POOL(d) (0x80000000ull + (u64)(d) * 0x10000000ull)
struct fdart {
    u8 mem[FD_NPAGES * PGSZ];
    u32 next; /* page 0 is the L0 table */
};
struct fmj {
    struct fdart d[2];
    u32 maps, unmaps, posts[2], polls[2], busy_for[2]; /* busy_for: flush_busy reports busy this many reads after a post */
    u32 busy_left[2];
    u32 fail_map_dart; /* 1 + dart: map_range fails there from the call number fail_map_at on */
    u32 fail_map_at;
    u32 refuse_post;
    u32 pre_busy[2]; /* busy before any post, for this many reads */
    int corrupt_dart;  /* -1 none; after a map call on this dart, the leaf of corrupt_page is overwritten */
    u32 corrupt_page;
    u32 unmap_calls;
    u32 pages_seen[2]; /* leaves written per dart */
};
static struct fmj fj;

static u64 fd_rd(void *c, u64 pa)
{
    struct fdart *d = c;
    u64 v, o = pa - (d == &fj.d[0] ? FD_POOL(0) : FD_POOL(1));

    memcpy(&v, d->mem + o, 8);
    return v;
}
static void fd_wr(void *c, u64 pa, u64 v)
{
    struct fdart *d = c;
    u64 o = pa - (d == &fj.d[0] ? FD_POOL(0) : FD_POOL(1));

    memcpy(d->mem + o, &v, 8);
}
static u64 fd_alloc(void *c)
{
    struct fdart *d = c;

    if (d->next >= FD_NPAGES)
        return 0;
    return (d == &fj.d[0] ? FD_POOL(0) : FD_POOL(1)) + (u64)d->next++ * PGSZ;
}
static struct dcpzc_pt_ops fpt(u32 dart)
{
    return (struct dcpzc_pt_ops){fd_rd, fd_wr, fd_alloc, &fj.d[dart]};
}
static u64 fl0(u32 dart)
{
    return FD_POOL(dart);
}
static int fm_map(void *c, u32 dart, u64 iova, u64 pa, u32 n, bool unc)
{
    struct dcpzc_pt_ops o = fpt(dart);

    (void)c;
    fj.maps++;
    if (fj.fail_map_dart == 1 + dart && fj.maps >= fj.fail_map_at)
        return -1;
    int rc = dcpzc_map_range(&o, fl0(dart), iova, pa, n, unc, NULL);
    if (!rc)
        fj.pages_seen[dart] += n;
    if (!rc && fj.corrupt_dart == (int)dart) {
        u64 pte, slot_iova = iova + (u64)fj.corrupt_page * PGSZ;
        if (fj.corrupt_page * 1ull < n + 0 && dcpzc_lookup(&o, fl0(dart), slot_iova, &pte) == 0) {
            /* find the leaf's address by a second walk through the ops: rewrite via map of the table */
            u64 t = fl0(dart);
            for (u32 l = 0; l < 2; l++)
                t = ((fd_rd(&fj.d[dart], t + 8 * dcpzc_idx(slot_iova, l)) >> 10) << 14);
            fd_wr(&fj.d[dart], t + 8 * dcpzc_idx(slot_iova, 2), pte ^ 0x10);
        }
    }
    return rc;
}
static int fm_unmap(void *c, u32 dart, u64 iova, u64 pa, u32 n, bool unc)
{
    struct dcpzc_pt_ops o = fpt(dart);

    (void)c;
    fj.unmap_calls++;
    fj.unmaps++;
    return dcpzc_unmap_range(&o, fl0(dart), iova, pa, n, unc);
}
static bool fm_post(void *c, u32 dart)
{
    (void)c;
    if (fj.refuse_post)
        return false;
    fj.posts[dart]++;
    fj.busy_left[dart] = fj.busy_for[dart];
    return true;
}
static bool fm_busy(void *c, u32 dart)
{
    (void)c;
    fj.polls[dart]++;
    if (fj.pre_busy[dart]) {
        fj.pre_busy[dart]--;
        return true;
    }
    if (fj.busy_left[dart]) {
        fj.busy_left[dart]--;
        return true;
    }
    return false;
}
static int fm_probe(void *c, u32 dart, u64 iova, u64 pa, bool unc)
{
    struct dcpzc_pt_ops o = fpt(dart);
    u64 pte;

    (void)c;
    int rc = dcpzc_lookup(&o, fl0(dart), iova, &pte);
    if (rc == 1)
        return 0;
    if (rc < 0)
        return -1;
    return pte == dcpzc_leaf(pa, unc) ? 1 : -1;
}
static const struct dcpx_mapjob_ops fops = {&fj, fm_map, fm_unmap, fm_post, fm_busy, fm_probe, NULL};
/* the range flush hook: told the job's pages, once per flush post, before the first TLB command of the job */
static u32 frg_calls, frg_pages, frg_posts_before;
static u64 frg_iova;
static void fm_range(void *c, u64 iova, u32 pages)
{
    (void)c;
    frg_calls++;
    frg_iova = iova;
    frg_pages = pages;
    frg_posts_before = fj.posts[0] + fj.posts[1];
}
static const struct dcpx_mapjob_ops fops_rg = {&fj, fm_map, fm_unmap, fm_post, fm_busy, fm_probe, fm_range};

static void fj_reset(void)
{
    memset(&fj, 0, sizeof fj);
    fj.corrupt_dart = -1;
}

/* run the job to a final stage; *visits counts the steps; each step is one 10 ms tick later (the flush ceiling is DCPX_MJ_FLUSH_US = 100 ms) */
static u32 run_job(struct dcpx_mapjob *j, u64 *now, u32 budget, u32 *visits)
{
    *visits = 0;
    while (dcpx_mapjob_running(j) && *visits < 2000) {
        *now += 10000;
        dcpx_mapjob_step(j, *now, budget, &fops);
        (*visits)++;
    }
    return j->stage;
}

static u64 leaf_at(u32 dart, u64 iova)
{
    struct dcpzc_pt_ops o = fpt(dart);
    u64 pte = 0;

    return dcpzc_lookup(&o, fl0(dart), iova, &pte) == 0 ? pte : 0;
}

#define JPA (GRAM_BASE + 0x10000000ull)
#define JIOVA (DCPF_IOVA_BASE + 7 * DCPF_SLOT_SPAN)

TEST(mapjob_start_rules)
{
    struct dcpx_mapjob j;

    memset(&j, 0, sizeof j);
    CHECK(!dcpx_mapjob_running(&j));
    CHECK_EQ(dcpx_mapjob_start(&j, 0, 7, JPA, JIOVA, 4, 1), -1);
    CHECK_EQ(dcpx_mapjob_start(&j, 3, 7, JPA, JIOVA, 4, 1), -1);
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 0, 1), -1);
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, DCPF_MAX_PAGES + 1, 1), -1);
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA + 0x1000, JIOVA, 4, 1), -1);
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA + 0x1000, 4, 1), -1);
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, ~0ull - 0x3fff, JIOVA, 4, 1), -1); /* wraps */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 8, JPA, JIOVA, 4, 1), -1);              /* slot out of range */
    CHECK_EQ(j.stage, DCPX_MJS_IDLE);
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 4, 1), 0);
    CHECK_EQ(j.stage, DCPX_MJS_DCP);
    CHECK(dcpx_mapjob_running(&j));
    CHECK(dcpx_mapjob_same(&j, DCPX_MJ_MAP, 7, JPA, 4));
    CHECK(!dcpx_mapjob_same(&j, DCPX_MJ_UNMAP, 7, JPA, 4));
    CHECK(!dcpx_mapjob_same(&j, DCPX_MJ_MAP, 6, JPA, 4));
    CHECK(!dcpx_mapjob_same(&j, DCPX_MJ_MAP, 7, JPA + PGSZ, 4));
    CHECK(!dcpx_mapjob_same(&j, DCPX_MJ_MAP, 7, JPA, 5));
    /* a second start while running is refused and changes nothing */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_UNMAP, 6, JPA, JIOVA, 4, 2), -1);
    CHECK_EQ(j.kind, DCPX_MJ_MAP);
    CHECK_EQ(j.slot, 7);
}

TEST(mapjob_tells_the_glue_the_pages_before_the_flush_post)
{
    struct dcpx_mapjob j;
    u64 now = 1000;

    fj_reset();
    frg_calls = frg_pages = frg_posts_before = 0;
    frg_iova = 0;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 100, now), 0);
    while (dcpx_mapjob_running(&j)) {
        now += 10000;
        dcpx_mapjob_step(&j, now, 64, &fops_rg);
    }
    CHECK_EQ(j.stage, DCPX_MJS_DONE);
    CHECK_EQ(frg_calls, 1);      /* one flush post, one range word set */
    CHECK_EQ(frg_iova, JIOVA);
    CHECK_EQ(frg_pages, 100);
    CHECK_EQ(frg_posts_before, 0); /* told before the first TLB command */
    CHECK_EQ(fj.posts[0], 1);
    CHECK_EQ(fj.posts[1], 1);
}

TEST(mapjob_maps_507_pages_in_chunks_of_64)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    fj.busy_for[0] = fj.busy_for[1] = 3; /* the flush is busy for 3 polls after the post */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 507, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
    CHECK_EQ(j.why, DCPX_MJW_NONE);
    /* 8 chunks per DART (7 x 64 + 59) = 16 map calls, each at most 64 pages */
    CHECK_EQ(fj.maps, 16);
    CHECK_EQ(fj.pages_seen[0], 507);
    CHECK_EQ(fj.pages_seen[1], 507);
    CHECK_EQ(j.visits, visits);
    CHECK_EQ(j.t_end_us, now);
    for (u32 i = 0; i < 507; i += 100) {
        CHECK_EQ(leaf_at(0, JIOVA + (u64)i * PGSZ), dcpzc_leaf(JPA + (u64)i * PGSZ, false));
        CHECK_EQ(leaf_at(1, JIOVA + (u64)i * PGSZ), dcpzc_leaf(JPA + (u64)i * PGSZ, true)); /* uncachable on dart-dispext only */
    }
    CHECK_EQ(leaf_at(0, JIOVA + 506ull * PGSZ), dcpzc_leaf(JPA + 506ull * PGSZ, false));
    CHECK_EQ(leaf_at(0, JIOVA + 507ull * PGSZ), 0); /* nothing past the end */
    CHECK_EQ(fj.posts[0], 1); /* one TLB command per DART */
    CHECK_EQ(fj.posts[1], 1);
    CHECK(fj.polls[0] >= 4); /* the busy flush was polled on later visits, not waited for */
    /* every visit did one thing: 16 chunks + 1 post + 3..4 polls + 8 verify chunks, never more than 507 pages' worth in a visit */
    CHECK(visits >= 16 + 1 + 4 + 8);
    CHECK(visits <= 16 + 1 + 8 + 8);
    CHECK(!dcpx_mapjob_running(&j));
    /* a finished job can be replaced */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_UNMAP, 7, JPA, JIOVA, 507, now), 0);
}

TEST(mapjob_one_action_per_visit)
{
    struct dcpx_mapjob j;
    u64 now = 1000;

    fj_reset();
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 130, now), 0);
    now += 10;
    CHECK_EQ(dcpx_mapjob_step(&j, now, 64, &fops), DCPX_MJS_DCP);
    CHECK_EQ(fj.pages_seen[0], 64);
    CHECK_EQ(fj.pages_seen[1], 0);
    dcpx_mapjob_step(&j, now += 10, 64, &fops);
    dcpx_mapjob_step(&j, now += 10, 64, &fops);
    CHECK_EQ(fj.pages_seen[0], 130);
    CHECK_EQ(j.stage, DCPX_MJS_DISP);
    CHECK_EQ(fj.posts[0], 0);
    /* budget 0 is treated as 1 page: it still makes progress */
    CHECK_EQ(dcpx_mapjob_step(&j, now += 10, 0, &fops), DCPX_MJS_DISP);
    CHECK_EQ(fj.pages_seen[1], 1);
    /* a step of a job that is not running does nothing */
    struct dcpx_mapjob idle;
    memset(&idle, 0, sizeof idle);
    u32 before = fj.maps;
    CHECK_EQ(dcpx_mapjob_step(&idle, now, 64, &fops), DCPX_MJS_IDLE);
    CHECK_EQ(fj.maps, before);
}

TEST(mapjob_flush_ceiling_fails_and_rolls_back)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    fj.busy_for[1] = 100000; /* dart-dispext never comes back from the flush */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 100, now), 0);
    /* flush ceiling = 100 ms, visits are one 10 ms tick apart: the 11th poll is past it */
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_FLUSH_CEIL);
    CHECK(visits < 60);
    /* the leaves were written, then removed (own leaves only), then flushed again; the second flush is also stuck: not rb_ok */
    CHECK_EQ(leaf_at(0, JIOVA), 0);
    CHECK_EQ(leaf_at(1, JIOVA), 0);
    CHECK(!j.rb_ok); /* the rollback flush could not be confirmed */
    /* a ceiling inside one visit gap: busy only for 1 poll passes (the ceiling is for what stays busy) */
    fj_reset();
    fj.busy_for[0] = fj.busy_for[1] = 1;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 100, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
}

/* the A2 ceiling was 1 ms measured across visits: on a 10 ms tick a flush that was still busy at its FIRST poll always failed. It is a failure
 * bound that tolerates the tick period now. */
TEST(mapjob_flush_busy_at_first_poll_done_at_second)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    fj.busy_for[0] = fj.busy_for[1] = 1; /* busy at the first poll after the post, idle at the second */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 20, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
    CHECK_EQ(j.why, DCPX_MJW_NONE);
    CHECK(fj.polls[0] >= 2);
    /* the same with the visits one 4-session round apart (40 ms): the second poll is inside the ceiling */
    fj_reset();
    fj.busy_for[0] = fj.busy_for[1] = 1;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 20, now), 0);
    for (visits = 0; dcpx_mapjob_running(&j) && visits < 100; visits++)
        dcpx_mapjob_step(&j, now += 40000, 64, &fops);
    CHECK_EQ(j.stage, DCPX_MJS_DONE);
    CHECK_EQ(j.why, DCPX_MJW_NONE);
    /* an UNMAP job has the same tolerance */
    fj.busy_for[0] = fj.busy_for[1] = 1;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_UNMAP, 7, JPA, JIOVA, 20, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
}

TEST(mapjob_flush_ceiling_is_a_bound_not_a_poll_count)
{
    struct dcpx_mapjob j;
    u64 now = 1000;

    fj_reset();
    fj.busy_for[0] = fj.busy_for[1] = 1000000; /* stuck */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 20, now), 0);
    /* two polls 40 ms apart are still inside the 100 ms ceiling (busy, not failed) ... */
    for (u32 i = 0; i < 3; i++)
        dcpx_mapjob_step(&j, now += 40000, 64, &fops);
    CHECK(j.stage == DCPX_MJS_FLUSH_POST || j.stage == DCPX_MJS_FLUSH_POLL);
    CHECK_EQ(j.why, DCPX_MJW_NONE);
    u64 t_flush = now;
    dcpx_mapjob_step(&j, now += 40000, 64, &fops);
    dcpx_mapjob_step(&j, now += 40000, 64, &fops);
    CHECK(t_flush < now);
    /* ... and past it the job fails (a failure bound) */
    for (u32 i = 0; i < 10 && dcpx_mapjob_running(&j); i++)
        dcpx_mapjob_step(&j, now += 40000, 64, &fops);
    CHECK_EQ(j.stage, DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_FLUSH_CEIL);
    CHECK(DCPX_MJ_FLUSH_US >= 50000u); /* tolerates a tick round of four sessions */
}

TEST(mapjob_flush_refused_by_the_glue)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    fj.refuse_post = 1;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 20, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_FLUSH_POST);
    CHECK_EQ(leaf_at(0, JIOVA), 0); /* rolled back */
    CHECK_EQ(leaf_at(1, JIOVA), 0);
    CHECK(!j.rb_ok); /* could not flush the rollback either */
    CHECK_EQ(fj.posts[0] + fj.posts[1], 0);
}

TEST(mapjob_busy_before_the_post_waits_then_fails)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    /* a DART still busy from an earlier flush: the post waits for it, a few visits are fine inside the ceiling */
    fj_reset();
    fj.pre_busy[0] = 1;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 20, now), 0);
    now += 10;
    dcpx_mapjob_step(&j, now, 64, &fops); /* dcp */
    dcpx_mapjob_step(&j, now, 64, &fops); /* disp, same instant: no time passed */
    CHECK_EQ(j.stage, DCPX_MJS_FLUSH_POST);
    dcpx_mapjob_step(&j, now + 100, 64, &fops); /* busy once, 100 us in */
    CHECK_EQ(j.stage, DCPX_MJS_FLUSH_POST);
    CHECK_EQ(fj.posts[0], 0);
    dcpx_mapjob_step(&j, now + 200, 64, &fops); /* idle: posted */
    CHECK_EQ(j.stage, DCPX_MJS_FLUSH_POLL);
    CHECK_EQ(fj.posts[0], 1);
    CHECK_EQ(fj.posts[1], 1);
    /* busy for good before the post: ceiling from the first look */
    memset(&j, 0, sizeof j);
    fj_reset();
    fj.pre_busy[1] = 1000;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 20, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_FLUSH_CEIL);
    CHECK_EQ(fj.posts[0] + fj.posts[1], 0);
}

TEST(mapjob_readback_mismatch_unmaps_what_was_written)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    fj.corrupt_dart = 1; /* dart-dispext: page 5 of the first chunk reads back as another leaf */
    fj.corrupt_page = 5;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 40, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_VERIFY);
    /* every leaf that is still ours was removed on both DARTs; the one that is not ours stays (own leaves only) */
    for (u32 i = 0; i < 40; i++) {
        CHECK_EQ(leaf_at(0, JIOVA + (u64)i * PGSZ), 0);
        if (i != 5)
            CHECK_EQ(leaf_at(1, JIOVA + (u64)i * PGSZ), 0);
    }
    CHECK(leaf_at(1, JIOVA + 5 * PGSZ) != 0);
    CHECK(!j.rb_ok); /* a leaf was left */
    CHECK(fj.posts[0] >= 2); /* the rollback was flushed */
}

TEST(mapjob_map_failure_rolls_back_the_written_chunks)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    /* dart-dispext fails on its second chunk: the dcp leaves (all) and the first chunk of disp are removed, then flushed, then FAIL */
    fj_reset();
    fj.fail_map_dart = 2;
    fj.fail_map_at = 4; /* calls: dcp 1, 2; disp 3 ok, 4 fails (100 pages = 2 chunks of 64) */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 100, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_MAP_DISP);
    CHECK(j.rb_ok);
    for (u32 i = 0; i < 100; i += 7) {
        CHECK_EQ(leaf_at(0, JIOVA + (u64)i * PGSZ), 0);
        CHECK_EQ(leaf_at(1, JIOVA + (u64)i * PGSZ), 0);
    }
    CHECK_EQ(fj.posts[0], 1); /* flushed once, after the rollback, never before */
    CHECK_EQ(fj.posts[1], 1);
    /* failing on the very first chunk of the first DART: nothing written, nothing to flush */
    fj_reset();
    fj.fail_map_dart = 1;
    fj.fail_map_at = 1;
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 100, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_MAP_DCP);
    CHECK(j.rb_ok);
    CHECK_EQ(fj.posts[0] + fj.posts[1], 0);
    CHECK_EQ(fj.unmap_calls, 0);
}

TEST(mapjob_unmap_removes_own_leaves_only)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 130, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
    /* a neighbour slot's leaves (another job) must survive */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 6, JPA + 0x10000000, DCPF_IOVA_BASE + 6 * DCPF_SLOT_SPAN, 10, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_UNMAP, 7, JPA, JIOVA, 130, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
    for (u32 i = 0; i < 130; i += 13) {
        CHECK_EQ(leaf_at(0, JIOVA + (u64)i * PGSZ), 0);
        CHECK_EQ(leaf_at(1, JIOVA + (u64)i * PGSZ), 0);
    }
    CHECK(leaf_at(0, DCPF_IOVA_BASE + 6 * DCPF_SLOT_SPAN) != 0);
    CHECK(leaf_at(1, DCPF_IOVA_BASE + 6 * DCPF_SLOT_SPAN + 9 * PGSZ) != 0);
    /* the unmap was flushed and its leaves read back empty */
    CHECK(fj.posts[0] >= 3);
    /* the tables stay: a second map of the same range works */
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 130, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
}

TEST(mapjob_unmap_of_a_foreign_leaf_fails_and_flushes_what_it_removed)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 128, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
    /* unmap with a wrong PA for the second chunk of dart-dcpext: the first 64 leaves are removed (and flushed), the job FAILs */
    u32 posts_before = fj.posts[0];
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_UNMAP, 7, JPA, JIOVA, 128, now), 0);
    /* corrupt page 100 of dart-dcpext */
    {
        u64 t = fl0(0), siova = JIOVA + 100 * PGSZ;
        for (u32 l = 0; l < 2; l++)
            t = ((fd_rd(&fj.d[0], t + 8 * dcpzc_idx(siova, l)) >> 10) << 14);
        fd_wr(&fj.d[0], t + 8 * dcpzc_idx(siova, 2), dcpzc_leaf(JPA + 0x7000000, false));
    }
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(j.why, DCPX_MJW_UNMAP_DCP);
    CHECK_EQ(leaf_at(0, JIOVA), 0);                      /* the first chunk is gone */
    CHECK(leaf_at(0, JIOVA + 100 * PGSZ) != 0);          /* the foreign leaf is not touched */
    CHECK(leaf_at(0, JIOVA + 70 * PGSZ) != 0);           /* nor the rest of its chunk (atomic) */
    CHECK_EQ(fj.posts[0], posts_before + 1);             /* what was removed got its flush */
    CHECK(j.rb_ok);                                      /* nothing of this job's own removal is unflushed */
}

TEST(mapjob_repeat_and_same_args)
{
    struct dcpx_mapjob j;
    u64 now = 1000;
    u32 visits;

    fj_reset();
    CHECK_EQ(dcpx_mapjob_start(&j, DCPX_MJ_MAP, 7, JPA, JIOVA, 10, now), 0);
    CHECK_EQ(run_job(&j, &now, 64, &visits), DCPX_MJS_DONE);
    CHECK(!dcpx_mapjob_same(&j, DCPX_MJ_MAP, 7, JPA, 10)); /* done: no longer "running" */
    CHECK_EQ(j.iova, JIOVA);
    CHECK_STR(dcpx_mapjob_why_name(DCPX_MJW_NONE), "none");
    CHECK_STR(dcpx_mapjob_why_name(DCPX_MJW_FLUSH_CEIL), "flush-ceiling");
    CHECK_STR(dcpx_mapjob_why_name(99), "?");
}

/* ---- W3 A3: the leaf rules of the no-wait DART primitives (dcpx_leaf.c: what dcpx_dart_map_nw / unmap_nw / probe call) ---- */

#define LB(slot) (DCPF_IOVA_BASE + (u64)(slot) * DCPF_SLOT_SPAN)

TEST(leaf_slot_window_numbers)
{
    u32 slot = 99;

    CHECK(dcpx_slot_iova_ok(LB(0), 1, &slot));
    CHECK_EQ(slot, 0);
    CHECK(dcpx_slot_iova_ok(LB(7), 4096, &slot));
    CHECK_EQ(slot, 7);
    CHECK(dcpx_slot_iova_ok(LB(3) + 100 * PGSZ, 3996, NULL));
    CHECK(!dcpx_slot_iova_ok(LB(3) + 100 * PGSZ, 3997, NULL)); /* crosses into slot 4 */
    CHECK(!dcpx_slot_iova_ok(LB(0) - PGSZ, 1, NULL));          /* below the window */
    CHECK(!dcpx_slot_iova_ok(DCPF_IOVA_BASE - DCPF_SLOT_SPAN, 1, NULL));
    CHECK(!dcpx_slot_iova_ok(LB(8), 1, NULL));                 /* the 9th slot does not exist */
    CHECK(!dcpx_slot_iova_ok(LB(0x100), 1, NULL));
    CHECK(!dcpx_slot_iova_ok(LB(1) + 0x1000, 1, NULL));        /* not 16 KiB aligned */
    CHECK(!dcpx_slot_iova_ok(LB(1), 0, NULL));
    CHECK(!dcpx_slot_iova_ok(LB(1), 4097, NULL));
    CHECK(!dcpx_slot_iova_ok(~0ull & ~(PGSZ - 1), 1, NULL));
    CHECK_EQ(DCPX_SLOT_IOVA_BASE, DCPF_IOVA_BASE);
}

TEST(leaf_layer_numbers)
{
    CHECK(dcpx_layer_ok(LB(7), 1920, 1080, 7680));
    CHECK(dcpx_layer_ok(LB(0), 1920, 1080, 7680 + 64)); /* a GOP-like stride */
    CHECK(!dcpx_layer_ok(LB(7), 1920, 1080, 7679));     /* stride below w * 4 */
    CHECK(!dcpx_layer_ok(LB(7), 0, 1080, 7680));
    CHECK(!dcpx_layer_ok(LB(7), 1920, 0, 7680));
    CHECK(dcpx_layer_ok(LB(7), 3840, 2160, 3840 * 4));   /* 4K BGRA8: 2025 pages fit one slot */
    CHECK(dcpx_layer_ok(LB(7), 5120, 2880, 5120 * 4));   /* 5K BGRA8: 3600 pages fit one 64 MiB slot */
    CHECK(!dcpx_layer_ok(LB(7), 7680, 4320, 7680 * 4));  /* 8K: 8100 pages, more than one slot */
    CHECK(!dcpx_layer_ok(DCPF_IOVA_BASE - PGSZ, 1920, 1080, 7680));
    CHECK(!dcpx_layer_ok(LB(7) + 3700 * PGSZ, 1920, 1080, 7680)); /* the surface would leave the slot's span */
    CHECK(!dcpx_layer_ok(LB(8), 64, 64, 256));
    CHECK(!dcpx_layer_ok(LB(0) + 1, 64, 64, 256));
}

#define LPA(n) (GRAM_BASE + 0x10000000ull + (u64)(n) * PGSZ)

TEST(leaf_map_only_inside_the_slot_window_and_its_admitted_range)
{
    struct dcpx_range adm[DCPF_SLOTS];
    struct dcpzc_pt_ops o;

    fj_reset();
    memset(adm, 0, sizeof adm);
    o = fpt(0);
    /* nothing admitted: refused, nothing written (G-1) */
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 20, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(leaf_at(0, LB(7)), 0);
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), NULL, 0, LB(7), LPA(0), 20, false), DCPX_LEAF_E_BOUND);
    adm[7] = (struct dcpx_range){LPA(0), 20 * PGSZ};
    /* a range admitted for slot 7 does not open slot 6, another PA, or one page more */
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(6), LPA(0), 20, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(1), 20, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 21, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0) + 0x1000, 1, false), DCPX_LEAF_E_BOUND); /* unaligned pa */
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, 7, LB(7), LPA(0), 20, false), DCPX_LEAF_E_BOUND); /* only 7 entries known */
    /* outside the window altogether, though the PA range is admitted */
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, 0x10010000000ull, LPA(0), 20, false), DCPX_LEAF_E_BOUND); /* the monitor's fb window */
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(8), LPA(0), 20, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(fj.d[0].next, 0); /* no table allocated for any refusal */
    CHECK_EQ(leaf_at(0, LB(7)), 0);
    CHECK_EQ(leaf_at(0, LB(6)), 0);
    /* the exact range, a sub-range: done */
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 20, false), 0);
    CHECK_EQ(leaf_at(0, LB(7)), dcpzc_leaf(LPA(0), false));
    CHECK_EQ(leaf_at(0, LB(7) + 19 * PGSZ), dcpzc_leaf(LPA(19), false));
    CHECK_EQ(leaf_at(0, LB(7) + 20 * PGSZ), 0);
    /* a second map over a mapped leaf: refused by the DART walk (never a change of an existing entry) */
    CHECK(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7) + 5 * PGSZ, LPA(5), 1, false) != 0);
    CHECK_EQ(leaf_at(0, LB(7) + 5 * PGSZ), dcpzc_leaf(LPA(5), false));
    /* dart-dispext: uncachable leaves */
    o = fpt(1);
    CHECK_EQ(dcpx_leaf_map(&o, fl0(1), adm, DCPF_SLOTS, LB(7), LPA(0), 20, true), 0);
    CHECK_EQ(leaf_at(1, LB(7)), dcpzc_leaf(LPA(0), true));
}

TEST(leaf_unmap_clears_only_leaves_dcpx_wrote)
{
    struct dcpx_range adm[DCPF_SLOTS];
    struct dcpzc_pt_ops o;
    u64 foreign;

    fj_reset();
    memset(adm, 0, sizeof adm);
    o = fpt(0);
    adm[7] = (struct dcpx_range){LPA(0), 20 * PGSZ};
    adm[6] = (struct dcpx_range){LPA(100), 20 * PGSZ};
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 20, false), 0);
    /* a foreign leaf (iBoot's, or another PA) inside the run: all-or-nothing, nothing cleared (G-2) */
    foreign = dcpzc_leaf(LPA(500), false);
    {
        u64 t = fl0(0);

        for (u32 l = 0; l < 2; l++)
            t = ((fd_rd(&fj.d[0], t + 8 * dcpzc_idx(LB(7), l)) >> 10) << 14);
        fd_wr(&fj.d[0], t + 8 * dcpzc_idx(LB(7) + 4 * PGSZ, 2), foreign);
    }
    CHECK(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 20, false) != 0);
    CHECK_EQ(leaf_at(0, LB(7)), dcpzc_leaf(LPA(0), false));            /* ours before the foreign one: still there */
    CHECK_EQ(leaf_at(0, LB(7) + 4 * PGSZ), foreign);                   /* the foreign leaf untouched */
    CHECK_EQ(leaf_at(0, LB(7) + 19 * PGSZ), dcpzc_leaf(LPA(19), false));
    /* only the foreign page: refused, kept */
    CHECK(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(7) + 4 * PGSZ, LPA(4), 1, false) != 0);
    CHECK_EQ(leaf_at(0, LB(7) + 4 * PGSZ), foreign);
    /* the other half of the same run, which is all ours: cleared */
    CHECK_EQ(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(7) + 5 * PGSZ, LPA(5), 15, false), 0);
    CHECK_EQ(leaf_at(0, LB(7) + 5 * PGSZ), 0);
    CHECK_EQ(leaf_at(0, LB(7) + 19 * PGSZ), 0);
    CHECK_EQ(leaf_at(0, LB(7) + 4 * PGSZ), foreign);
    /* an empty slot, the wrong cachability, the wrong PA */
    CHECK(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(6), LPA(100), 5, false) != 0);
    CHECK(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 4, true) != 0);   /* ours are cacheable here */
    CHECK_EQ(leaf_at(0, LB(7)), dcpzc_leaf(LPA(0), false));
    CHECK(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(1), 4, false) != 0);
    CHECK_EQ(leaf_at(0, LB(7)), dcpzc_leaf(LPA(0), false));
    /* our leaf, but the range is not (or no longer) admitted, or the iova is outside the window: refused before any walk */
    adm[7].len = 0;
    CHECK_EQ(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 4, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(leaf_at(0, LB(7)), dcpzc_leaf(LPA(0), false));
    adm[7].len = 20 * PGSZ;
    CHECK_EQ(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, 0x10010000000ull, LPA(0), 4, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(dcpx_leaf_unmap(&o, fl0(0), NULL, 0, LB(7), LPA(0), 4, false), DCPX_LEAF_E_BOUND);
    CHECK_EQ(leaf_at(0, LB(7)), dcpzc_leaf(LPA(0), false));
    /* the rest of ours goes with its own, exact PA */
    CHECK_EQ(dcpx_leaf_unmap(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 4, false), 0);
    CHECK_EQ(leaf_at(0, LB(7)), 0);
}

TEST(leaf_probe_is_a_read_in_the_window)
{
    struct dcpx_range adm[DCPF_SLOTS];
    struct dcpzc_pt_ops o = fpt(0);

    fj_reset();
    memset(adm, 0, sizeof adm);
    adm[7] = (struct dcpx_range){LPA(0), 4 * PGSZ};
    CHECK_EQ(dcpx_leaf_probe(&o, fl0(0), LB(7), LPA(0), false), 0); /* empty */
    CHECK_EQ(dcpx_leaf_map(&o, fl0(0), adm, DCPF_SLOTS, LB(7), LPA(0), 4, false), 0);
    CHECK_EQ(dcpx_leaf_probe(&o, fl0(0), LB(7), LPA(0), false), 1);
    CHECK_EQ(dcpx_leaf_probe(&o, fl0(0), LB(7), LPA(1), false), -1);     /* another PA */
    CHECK_EQ(dcpx_leaf_probe(&o, fl0(0), LB(7), LPA(0), true), -1);      /* another cachability */
    CHECK_EQ(dcpx_leaf_probe(&o, fl0(0), 0x10010000000ull, LPA(0), false), -1); /* outside the slot window */
}

/* ---- W3 A4: the per-display flip state, the hot scheduler, DISPLAY_EV ---- */

static bool lock_all(void *ctx, unsigned i)
{
    (void)ctx;
    (void)i;
    return true;
}

static bool lock_not1(void *ctx, unsigned i)
{
    (void)ctx;
    return i != 1;
}

TEST(a4_sched_tries_hot_sessions_first_and_still_serves_the_others)
{
    struct dcpx_sched s;

    memset(&s, 0, sizeof s);
    /* 2 is hot: it is taken although 0 comes first in the rotation */
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 1u << 2, lock_all, NULL), 2);
    CHECK_EQ(s.next, 3);
    /* no hot session: the plain round robin from `next` */
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, lock_all, NULL), 3);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0, lock_all, NULL), 0);
    /* fairness among hot sessions: 1 and 3 hot, they alternate */
    memset(&s, 0, sizeof s);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0xa, lock_all, NULL), 1);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0xa, lock_all, NULL), 3);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 0xa, lock_all, NULL), 1);
    /* a hot session whose lock is held: the visit goes on to the idle ones (and counts the skip once) */
    memset(&s, 0, sizeof s);
    CHECK_EQ(dcpx_sched_pick(&s, 0xf, 1u << 1, lock_not1, NULL), 0);
    CHECK_EQ(s.skipped_busy, 1);
    /* a hot bit of a session that is not usable is ignored */
    memset(&s, 0, sizeof s);
    CHECK_EQ(dcpx_sched_pick(&s, 0x5, 1u << 1, lock_all, NULL), 0);
    CHECK_EQ(dcpx_sched_pick(&s, 0, 0xf, lock_all, NULL), -1);
}

TEST(a4_sched_hot_run_cannot_starve_an_idle_session)
{
    struct dcpx_sched s;
    int idle_served = 0;

    memset(&s, 0, sizeof s);
    /* session 0 is hot all the time: after DCPX_HOT_RUN hot visits in a row one visit looks at the others first */
    for (int k = 0; k < 40; k++) {
        int i = dcpx_sched_pick(&s, 0x3, 1u << 0, lock_all, NULL);

        CHECK(i >= 0);
        idle_served += i == 1;
        s.next = 0; /* keep the rotation on the hot one: the worst case for the others */
    }
    CHECK(idle_served >= 40 / (int)(DCPX_HOT_RUN + 1) - 1);
    CHECK(idle_served <= 40 / (int)(DCPX_HOT_RUN + 1) + 1);
}

TEST(a4_dev_note_returns_the_edge_and_the_ev_word_follows_the_state)
{
    u32 mask = 0;
    struct dcpx_svc_view v = {.present = true, .attach_rc = 0};
    u32 w0, w1;

    CHECK_EQ(dcpx_dev_note(&mask, 2), 0);   /* the 0 -> non-zero edge */
    CHECK_EQ(dcpx_dev_note(&mask, 3), 4);   /* not an edge: the old mask */
    CHECK_EQ(dcpx_dev_note(&mask, 2), 0xc); /* already set */
    CHECK_EQ(dcpx_dev_note(&mask, 0), ~0u); /* out of the set: nothing noted */
    CHECK_EQ(dcpx_dev_note(&mask, 5), ~0u);
    CHECK_EQ(mask, 0xc);
    w0 = dcpx_svc_ev_word(&v);
    CHECK_EQ(dcpx_svc_ev_word(&v), w0);
    v.linked = true;
    w1 = dcpx_svc_ev_word(&v);
    CHECK(w1 != w0);
    v.modeset = true;
    v.mm_stage = DCPX_MM_SET;
    CHECK(dcpx_svc_ev_word(&v) != w1);
    w1 = dcpx_svc_ev_word(&v);
    v.flip_ok = true;
    CHECK(dcpx_svc_ev_word(&v) != w1);
    w1 = dcpx_svc_ev_word(&v);
    v.home = true;
    CHECK(dcpx_svc_ev_word(&v) != w1);
    w1 = dcpx_svc_ev_word(&v);
    v.dead = true;
    CHECK(dcpx_svc_ev_word(&v) != w1);
    /* the counters do not move it */
    w1 = dcpx_svc_ev_word(&v);
    v.msgs = 99;
    v.syslog_lines = 5;
    v.mode_gen = 7;
    CHECK_EQ(dcpx_svc_ev_word(&v), w1);
}

static struct dcpx_svc_view xv(void)
{
    struct dcpx_svc_view v = {.present = true, .attach_rc = 0, .linked = true, .modeset = true, .mm_stage = DCPX_MM_SET, .width = 1920, .height = 1080, .hz = 60,
                              .flip_ok = true, .mode_gen = 1};

    return v;
}

static struct dcpx_xf xfx;
static struct dcpx_hide_plan xhp;
static struct dcpx_range xel2[1];

static struct dcpx_map_rule xrule(void)
{
    memset(&xhp, 0, sizeof xhp);
    xhp.ok = true;
    xel2[0] = (struct dcpx_range){GRAM_BASE + 0x40000000ull, 0x2000000};
    return (struct dcpx_map_rule){.win_base = GRAM_BASE, .win_len = 0x100000000ull, .hide = &xhp, .el2 = xel2, .nel2 = 1};
}

/* a MAP call and the job it queues, run to its end through the fake DARTs; returns the call's last answer */
static s32 xmap(struct dcpx_svc_view *v, u64 slot, u64 pa, u64 len, u64 stride, u64 *now, u64 out[6])
{
    struct dcpx_map_rule m = xrule();
    u64 a[5] = {slot, pa, len, stride, 0};
    s32 rc = dcpx_svc_map(&xfx, v, &m, gram_all, *now, a, out);
    u32 visits;

    if (rc == DCPF_E_BUSY && dcpx_mapjob_running(&xfx.job)) {
        CHECK_EQ(dcpx_svc_map(&xfx, v, &m, gram_all, *now, a, out), DCPF_E_BUSY); /* the repeated call while it runs */
        run_job(&xfx.job, now, 64, &visits);
        CHECK(dcpx_xf_job_finish(&xfx) != DCPX_XJ_NONE);
        rc = dcpx_svc_map(&xfx, v, &m, gram_all, *now, a, out);
    }
    return rc;
}

static void xreset(void)
{
    fj_reset();
    memset(&xfx, 0, sizeof xfx);
}

#define XHOME (GRAM_BASE + 0x10000000ull)
#define XPA(i) (GRAM_BASE + 0x20000000ull + (u64)(i) * 0x1000000ull)
#define XHOME_LEN (507 * PGSZ)

TEST(a4_map_home_first_then_a_slot_and_the_core_opens_with_home)
{
    struct dcpx_svc_view v = xv();
    u64 now = 1000, o[6];
    bool ab;

    xreset();
    /* a slot other than home before home: no session */
    {
        struct dcpx_map_rule m = xrule();
        u64 a[5] = {3, XPA(0), 4 * PGSZ, 0, 0};

        CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_NO_SESSION);
    }
    CHECK_EQ(xmap(&v, DCPX_HOME_SLOT, XHOME, XHOME_LEN, 0, &now, o), DCPF_OK);
    CHECK_EQ(o[0], DCPF_IOVA_BASE + 7 * DCPF_SLOT_SPAN);
    CHECK(xfx.slots.home);
    CHECK_EQ(xfx.slots.home_stride, 1920 * 4);
    CHECK(!xfx.open); /* the core opens with the next sync */
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
    CHECK(xfx.open);
    CHECK_EQ(xfx.f.scr_w, 1920);
    CHECK_EQ(xfx.f.scr_h, 1080);
    CHECK_EQ(xfx.f.gop.iova, DCPF_IOVA_BASE + 7 * DCPF_SLOT_SPAN);
    CHECK_EQ(xfx.f.gop.stride, 1920 * 4);
    CHECK_EQ(xfx.f.gate_us, dcpf_period_us(60));
    CHECK(xfx.f.slot[7].mapped);
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 0);
    /* the same call again after the job: the IOVA (idempotent); a different range for the busy slot: busy */
    {
        struct dcpx_map_rule m = xrule();
        u64 a[5] = {DCPX_HOME_SLOT, XHOME, XHOME_LEN, 0, 0}, b[5] = {DCPX_HOME_SLOT, XHOME + 0x100000, XHOME_LEN, 0, 0};

        CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_OK);
        CHECK_EQ(o[0], DCPF_IOVA_BASE + 7 * DCPF_SLOT_SPAN);
        CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, b, o), DCPF_E_BUSY);
    }
    /* a normal slot now maps and registers with the core when its job is done */
    CHECK_EQ(xmap(&v, 3, XPA(0), 64 * PGSZ, 0, &now, o), DCPF_OK);
    CHECK_EQ(o[0], DCPF_IOVA_BASE + 3 * DCPF_SLOT_SPAN);
    CHECK(xfx.f.slot[3].mapped);
    CHECK_EQ(xfx.f.slot[3].size, 64 * PGSZ);
    CHECK_EQ(xfx.n_maps, 2);
    CHECK_EQ(leaf_at(0, DCPF_IOVA_BASE + 3 * DCPF_SLOT_SPAN), dcpzc_leaf(XPA(0), false));
}

TEST(a4_map_refusals_and_the_job_rules)
{
    struct dcpx_svc_view v = xv();
    struct dcpx_map_rule m = xrule();
    u64 now = 1000, o[6], a[5];

    xreset();
    /* not ready: not in MODESET, slot window not free, dead, absent */
    v.modeset = false;
    a[0] = DCPX_HOME_SLOT, a[1] = XHOME, a[2] = XHOME_LEN, a[3] = 0, a[4] = 0;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_NO_PIPE);
    v = xv();
    v.flip_ok = false;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_NO_PIPE);
    v = xv();
    v.dead = true;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_NO_PIPE);
    v = xv();
    for (int i = 0; i < 6; i++)
        CHECK_EQ(o[i], 0);
    CHECK(!dcpx_mapjob_running(&xfx.job)); /* nothing was queued */
    /* invalid: slot, stride (not a multiple of 64, below w * 4), length that does not hold the surface, unaligned */
    a[0] = 8;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_INVALID);
    a[0] = DCPX_HOME_SLOT;
    a[3] = 1920 * 4 + 32;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_INVALID);
    a[3] = 1920 * 4 - 64;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_INVALID);
    a[3] = 0;
    a[2] = 100 * PGSZ; /* 100 pages cannot hold 1080 rows of 7680 bytes */
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_INVALID);
    a[2] = XHOME_LEN;
    a[1] = XHOME + 0x1000;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_INVALID);
    /* denied: outside the window, EL2's range, not guest RAM */
    a[1] = GRAM_BASE - PGSZ;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_DENIED);
    a[1] = xel2[0].pa + 0x100000;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_DENIED);
    a[1] = XHOME;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_none, now, a, o), DCPF_E_DENIED);
    CHECK(!xfx.slots.admitted[DCPX_HOME_SLOT].len); /* no refusal admits anything */
    CHECK(!dcpx_slot_bound(&xfx.slots, XHOME, PGSZ));
    /* a stride above w * 4 is kept (the GOP mirror's case) */
    a[3] = 8192;
    a[2] = 8192ull * 1080;
    a[2] = (a[2] + PGSZ - 1) & ~(PGSZ - 1);
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_BUSY);
    CHECK_EQ(xfx.slots.home_stride, 8192);
    /* the leaf bound already covers the queued job (the third bound) */
    CHECK(dcpx_slot_bound(&xfx.slots, XHOME, PGSZ));
    /* a different MAP while the job runs: busy, nothing queued */
    a[0] = 2;
    a[3] = 0;
    a[2] = PGSZ;
    a[1] = XPA(1);
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_BUSY);
    CHECK(!xfx.slots.admitted[2].len);
    CHECK_EQ(xfx.n_maps, 1);
}

TEST(a4_map_job_failure_is_reported_once_and_releases_the_slot)
{
    struct dcpx_svc_view v = xv();
    struct dcpx_map_rule m = xrule();
    u64 now = 1000, o[6], a[5] = {DCPX_HOME_SLOT, XHOME, XHOME_LEN, 0, 0};
    u32 visits;

    xreset();
    fj.fail_map_dart = 1 + 1; /* dart-dispext refuses from the first call */
    fj.fail_map_at = 1;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_BUSY);
    CHECK_EQ(run_job(&xfx.job, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(dcpx_xf_job_finish(&xfx), DCPX_XJ_MAP_FAIL);
    CHECK_EQ(dcpx_xf_job_finish(&xfx), DCPX_XJ_NONE); /* once */
    CHECK(!xfx.slots.home);
    CHECK(xfx.job.rb_ok);
    CHECK(!xfx.slots.admitted[DCPX_HOME_SLOT].len); /* rolled back completely: released */
    CHECK_EQ(xfx.n_job_fail, 1);
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_DART); /* the failure is told once ... */
    CHECK_EQ(leaf_at(0, JIOVA), 0);                                          /* ... and the rollback left no leaf */
    fj.fail_map_dart = 0;
    CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_BUSY); /* ... then it is a new MAP */
    CHECK_EQ(run_job(&xfx.job, &now, 64, &visits), DCPX_MJS_DONE);
    CHECK_EQ(dcpx_xf_job_finish(&xfx), DCPX_XJ_MAP_OK);
}

TEST(a4_unmap_rules_and_the_core_closes_with_home)
{
    struct dcpx_svc_view v = xv();
    u64 now = 1000, o[6], a[5] = {0};
    u32 visits;
    bool ab;

    xreset();
    CHECK_EQ(xmap(&v, DCPX_HOME_SLOT, XHOME, XHOME_LEN, 0, &now, o), DCPF_OK);
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
    CHECK_EQ(xmap(&v, 2, XPA(0), 8 * PGSZ, 0, &now, o), DCPF_OK);
    /* a slot that is not admitted, out of range, a dead / absent session */
    a[0] = 5;
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, a, o), DCPF_E_INVALID);
    a[0] = 9;
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, a, o), DCPF_E_INVALID);
    v.dead = true;
    a[0] = 2;
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, a, o), DCPF_E_NO_PIPE);
    v = xv();
    /* slot 2 on screen: the core refuses (busy) and nothing is queued */
    xfx.f.shown = 2;
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, a, o), DCPF_E_BUSY);
    CHECK(!dcpx_mapjob_running(&xfx.job));
    xfx.f.shown = DCPF_SLOT_GOP;
    /* slot 2 goes: queued, busy until done, then OK for the same call, and the leaves are gone */
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, false, now, a, o), DCPF_E_BUSY);
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, false, now, a, o), DCPF_E_BUSY);
    CHECK_EQ(run_job(&xfx.job, &now, 64, &visits), DCPX_MJS_DONE);
    CHECK_EQ(dcpx_xf_job_finish(&xfx), DCPX_XJ_UNMAP_OK);
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, false, now, a, o), DCPF_OK);
    CHECK(!xfx.slots.admitted[2].len);
    CHECK(!xfx.f.slot[2].mapped);
    CHECK_EQ(leaf_at(0, DCPF_IOVA_BASE + 2 * DCPF_SLOT_SPAN), 0);
    CHECK_EQ(leaf_at(1, DCPF_IOVA_BASE + 2 * DCPF_SLOT_SPAN), 0);
    CHECK(xfx.open);
    /* home: refused while the link is not idle, allowed when it is */
    a[0] = DCPX_HOME_SLOT;
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, false, now, a, o), DCPF_E_BUSY);
    CHECK(!dcpx_mapjob_running(&xfx.job));
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, a, o), DCPF_E_BUSY);
    CHECK_EQ(run_job(&xfx.job, &now, 64, &visits), DCPX_MJS_DONE);
    CHECK_EQ(dcpx_xf_job_finish(&xfx), DCPX_XJ_UNMAP_OK);
    CHECK(!xfx.open);
    CHECK(!xfx.slots.home);
    CHECK_EQ(xfx.slots.home_stride, 0);
    CHECK_EQ(leaf_at(0, JIOVA), 0);
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 0); /* no home: stays closed */
}

TEST(a4_unmap_failure_keeps_the_slot_admitted)
{
    struct dcpx_svc_view v = xv();
    u64 now = 1000, o[6], a[5] = {2, 0, 0, 0, 0};
    u32 visits;
    bool ab;

    xreset();
    CHECK_EQ(xmap(&v, DCPX_HOME_SLOT, XHOME, XHOME_LEN, 0, &now, o), DCPF_OK);
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
    CHECK_EQ(xmap(&v, 2, XPA(0), 8 * PGSZ, 0, &now, o), DCPF_OK);
    {
        /* a foreign leaf inside the run: the exact-leaf rule refuses (G-2) */
        u64 t = fl0(0), iova = DCPF_IOVA_BASE + 2 * DCPF_SLOT_SPAN + 3 * PGSZ;

        for (u32 l = 0; l < 2; l++)
            t = ((fd_rd(&fj.d[0], t + 8 * dcpzc_idx(iova, l)) >> 10) << 14);
        fd_wr(&fj.d[0], t + 8 * dcpzc_idx(iova, 2), dcpzc_leaf(XPA(5), false));
    }
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, a, o), DCPF_E_BUSY);
    CHECK_EQ(run_job(&xfx.job, &now, 64, &visits), DCPX_MJS_FAIL);
    CHECK_EQ(dcpx_xf_job_finish(&xfx), DCPX_XJ_UNMAP_FAIL);
    CHECK(xfx.slots.admitted[2].len); /* still admitted: leaves of ours may remain, the third bound must cover them */
    CHECK(xfx.f.slot[2].mapped);
    CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, a, o), DCPF_E_DART); /* told once */
}

TEST(a4_show_gate_and_status_follow_the_core)
{
    struct dcpx_svc_view v = xv();
    u64 now = 1000, o[6], sh[5];
    u32 visits;
    bool ab;

    xreset();
    /* SHOW before home: no session; GATE too */
    sh[0] = DCPF_SLOT_GOP, sh[1] = sh[2] = sh[3] = sh[4] = 0;
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_NO_SESSION);
    CHECK_EQ(dcpx_svc_gate(&xfx, &v, sh, o), DCPF_E_NO_SESSION);
    CHECK_EQ(xmap(&v, DCPX_HOME_SLOT, XHOME, XHOME_LEN, 0, &now, o), DCPF_OK);
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_NO_SESSION); /* mapped, the core opens with the sync */
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
    CHECK_EQ(xmap(&v, 1, XPA(0), 507 * PGSZ, 0, &now, o), DCPF_OK);
    /* SHOW home */
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_OK);
    CHECK_EQ(o[0], 1);
    CHECK_EQ(xfx.pend, DCPF_ACT_BEGIN);
    CHECK_EQ(xfx.f.st, DCPF_ST_BUSY);
    /* a second one while the swap is in flight: busy (the core's rule) and nothing changes */
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_BUSY);
    CHECK_EQ(o[0], 0);
    /* finish it by the core's own replies (begin, layer, end), the latch gate then ends the swap */
    CHECK_EQ(dcpf_reply(&xfx.f, 0, 77, now + 10), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_reply(&xfx.f, 0, 0, now + 20), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&xfx.f, 0, 0, now + 30), DCPF_ACT_NONE);
    CHECK(dcpf_latch_poll(&xfx.f, now + 30 + xfx.f.gate_us + 1));
    xfx.pend = DCPF_ACT_NONE;
    CHECK_EQ(xfx.f.st, DCPF_ST_IDLE);
    /* SHOW slot 1: whole screen BGRA8 at the stride; a wrong size or format is invalid */
    sh[0] = 1;
    sh[1] = 1920u | (1080u << 16) | ((u64)DCPF_FMT_BGRA << 32);
    sh[2] = 1920 * 4;
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_OK);
    CHECK_EQ(o[0], 2);
    xfx.f.st = DCPF_ST_IDLE; /* abandon that swap for the test */
    xfx.pend = DCPF_ACT_NONE;
    sh[1] = 1280u | (720u << 16) | ((u64)DCPF_FMT_BGRA << 32);
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_INVALID);
    sh[1] = 1920u | (1080u << 16) | ((u64)DCPF_FMT_BGRA << 32);
    sh[0] = 4; /* a slot that is not mapped */
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_INVALID);
    sh[0] = 9;
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_INVALID);
    /* the endpoint is the mode machine's, or a SET_MODE waits for it: busy */
    sh[0] = 1;
    v.mm_stage = DCPX_MM_POWER; /* a view that still says modeset while the machine runs: busy */
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_BUSY);
    v.modeset = false; /* the published view of a machine that is not SET: no pipe */
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_NO_PIPE);
    v = xv();
    dcpx_xf_request_mode(&xfx, 1920, 1080, 60);
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_BUSY);
    xfx.req_valid = false;
    /* a slot whose unmap job runs is not shown */
    {
        u64 ua[5] = {1, 0, 0, 0, 0};

        CHECK_EQ(dcpx_svc_unmap(&xfx, &v, true, now, ua, o), DCPF_E_BUSY);
        CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_BUSY);
        run_job(&xfx.job, &now, 64, &visits);
        CHECK(dcpx_xf_job_finish(&xfx) == DCPX_XJ_UNMAP_OK);
    }
    /* not ready: no pipe */
    v.flip_ok = false;
    CHECK_EQ(dcpx_svc_show(&xfx, &v, now, sh, o), DCPF_E_NO_PIPE);
    v = xv();
    /* GATE: default = one period at the mode's Hz, a number, too large is invalid, x3 is ignored */
    {
        u64 g[5] = {DCPF_GATE_DEFAULT, 0xff, 0, 0, 0};

        CHECK_EQ(dcpx_svc_gate(&xfx, &v, g, o), DCPF_OK);
        CHECK_EQ(o[0], dcpf_period_us(60));
        CHECK(!xfx.f.gate_sub);
        g[0] = 5000;
        CHECK_EQ(dcpx_svc_gate(&xfx, &v, g, o), DCPF_OK);
        CHECK_EQ(o[0], 5000);
        g[0] = DCPF_GATE_MAX_US + 1;
        CHECK_EQ(dcpx_svc_gate(&xfx, &v, g, o), DCPF_E_INVALID);
        g[0] = 0;
        CHECK_EQ(dcpx_svc_gate(&xfx, &v, g, o), DCPF_OK);
        CHECK_EQ(o[0], 0);
    }
    /* STATUS(d) is the core's layout once it exists */
    v.flip = &xfx.f;
    CHECK_EQ(dcpx_svc_status(&v, 0, o), DCPF_OK);
    CHECK_EQ(o[0], xfx.f.seq_submitted);
}

TEST(a4_sync_closes_on_a_mode_change_and_reopens_with_the_slots)
{
    struct dcpx_svc_view v = xv();
    u64 now = 1000, o[6];
    bool ab = true;

    xreset();
    CHECK_EQ(xmap(&v, DCPX_HOME_SLOT, XHOME, XHOME_LEN, 0, &now, o), DCPF_OK);
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
    CHECK(!ab);
    CHECK_EQ(xmap(&v, 4, XPA(0), 4 * PGSZ, 0, &now, o), DCPF_OK);
    xfx.t_ok = 1;
    xfx.f.n_ok = 5;
    xfx.f.n_fail = 2;
    xfx.sw_posted = true;
    xfx.pend = DCPF_ACT_LAYER;
    /* the machine left SET (a new SET_MODE, or the link went): closed, a posted command is to be abandoned, the counts are kept */
    v.modeset = false;
    v.mm_stage = DCPX_MM_HPD;
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), -1);
    CHECK(ab);
    CHECK(!xfx.open);
    CHECK(!xfx.sw_posted);
    CHECK_EQ(xfx.pend, DCPF_ACT_NONE);
    CHECK_EQ(xfx.t_ok, 6);
    CHECK_EQ(xfx.t_fail, 2);
    CHECK(xfx.slots.home); /* home stays mapped */
    CHECK(xfx.slots.admitted[4].len);
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 0);
    CHECK(!ab);
    /* SET again with another generation: the core opens again and re-registers every mapped slot, home included */
    v = xv();
    v.mode_gen = 2;
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
    CHECK_EQ(xfx.gen, 2);
    CHECK(xfx.f.slot[4].mapped);
    CHECK(xfx.f.slot[7].mapped);
    CHECK_EQ(xfx.f.n_ok, 0);
    /* the same mode, another generation while open: closed (a re-set means a new picture) */
    v.mode_gen = 3;
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), -1);
    /* a new mode that home does not fit: stays closed */
    v = xv();
    v.mode_gen = 4;
    v.width = 3840;
    v.height = 2160;
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 0);
    CHECK(!xfx.open);
    /* a slot being mapped when the core opens is registered by its job's end, not by the open */
    v = xv();
    v.mode_gen = 5;
    xfx.slots.home_stride = 1920 * 4;
    {
        struct dcpx_map_rule m = xrule();
        u64 a[5] = {5, XPA(2), 4 * PGSZ, 0, 0};

        CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_NO_SESSION); /* closed: home first */
    }
    CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
    {
        struct dcpx_map_rule m = xrule();
        u64 a[5] = {5, XPA(2), 4 * PGSZ, 0, 0};
        u32 visits;

        CHECK_EQ(dcpx_svc_map(&xfx, &v, &m, gram_all, now, a, o), DCPF_E_BUSY);
        v.mode_gen = 6;
        CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), -1);
        v.mode_gen = 7;
        CHECK_EQ(dcpx_xf_sync(&xfx, &v, &ab), 1);
        CHECK(!xfx.f.slot[5].mapped); /* its job has not finished */
        run_job(&xfx.job, &now, 64, &visits);
        CHECK_EQ(dcpx_xf_job_finish(&xfx), DCPX_XJ_MAP_OK);
        CHECK(xfx.f.slot[5].mapped);
    }
}

TEST(a4_set_mode_request_is_recorded_not_started)
{
    struct dcpx_xf x;
    struct dcpx_svc_view v = xv();
    u32 act, w, h, hz;

    memset(&x, 0, sizeof x);
    /* another mode while SET is a start (the decision), and once recorded the next SET_MODE is busy: the tick has not started the machine yet */
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, 1280u | (720u << 16) | (60ull << 32), &act, &w, &h, &hz), DCPF_OK);
    CHECK_EQ(act, 1);
    dcpx_xf_request_mode(&x, w, h, hz);
    CHECK(x.req_valid);
    CHECK_EQ(x.req_w, 1280);
    CHECK_EQ(x.req_h, 720);
    CHECK_EQ(x.req_hz, 60);
    v.swap_busy = v.req_pending = x.req_valid; /* what the glue's view says */
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, 1280u | (720u << 16) | (60ull << 32), &act, &w, &h, &hz), DCPF_E_BUSY);
}

/* ---- the modes of Windows: any size of the list, one display after the other ---- */

/* sizes and rates of the timing list the DCP had for a Studio Display XDR on 2026-12-25 (16.16) */
static const u32 xdr_modes[51][3] = {
    {800, 600, 0x3c0000}, {1024, 768, 0x3c0000}, {1280, 720, 0x3c0000}, {1280, 768, 0x3c0000}, {1280, 1024, 0x3c0000}, {1400, 1050, 0x3c0000},
    {1680, 1050, 0x3c0000}, {1600, 1200, 0x3c0000}, {1920, 1080, 0x3c0000}, {1920, 1200, 0x3c0000}, {2048, 1536, 0x3c0000}, {2560, 1440, 0x3c0000},
    {2560, 1600, 0x3c0000}, {3840, 2160, 0x3c0000}, {4096, 2160, 0x3c0000}, {5120, 2160, 0x3c0000}, {5120, 2880, 0x3c0000}, {3840, 2160, 0x3bffdf},
    {1920, 1080, 0x3c0000}, {3840, 2160, 0x3bf04b}, {3840, 2160, 0x31ffd3}, {3840, 2160, 0x2fff8b}, {3840, 2160, 0x2ff36c}, {2560, 1440, 0x3bfff9},
    {5120, 2880, 0x3bffef}, {2560, 2880, 0x3bfff9}, {5120, 2880, 0x780ab9}, {3840, 2160, 0x780ab7}, {2560, 1440, 0x780acf}, {5120, 2880, 0x3bf0a4},
    {5120, 2880, 0x320000}, {5120, 2880, 0x2ffff9}, {5120, 2880, 0x2ff3c6}, {5120, 2880, 0x780011}, {3840, 2160, 0x77ffdd}, {2560, 1440, 0x780000},
    {2560, 2880, 0x780abf}, {1920, 1080, 0x780a84}, {1920, 2160, 0x780abf}, {2560, 2880, 0x3c055c}, {2560, 1440, 0x3bf09e}, {1920, 1080, 0x3bf090},
    {2560, 1440, 0x31ffd4}, {1920, 1080, 0x320000}, {2560, 1440, 0x2ff3a9}, {2560, 1440, 0x2fffd4}, {1920, 1080, 0x2ff3b9}, {1920, 1080, 0x300000},
    {2560, 2880, 0x77ffeb}, {1920, 1080, 0x77ffc7}, {1920, 2160, 0x780000},
};

TEST(guest_mode_takes_each_size_at_each_whole_rate_of_the_list)
{
    static u8 tm[12 + 51 * 24];
    static const u32 want[][4] = {/* w, h, hz, index */
        {5120, 2880, 60, 16}, {5120, 2880, 50, 30}, {5120, 2880, 48, 31}, {3840, 2160, 120, 27}, {3840, 2160, 60, 13}, {3840, 2160, 50, 20}, {3840, 2160, 48, 21}, {2560, 1440, 120, 28},
        {2560, 1440, 60, 11}, {2560, 1440, 50, 42}, {2560, 1440, 48, 45}, {1920, 1080, 120, 37}, {1920, 1080, 60, 8}, {1920, 1080, 50, 43}, {1920, 1080, 48, 47}, {5120, 2160, 60, 15},
        {1400, 1050, 60, 5}, {800, 600, 60, 0}};
    u8 cm[12 + 24], body[DCPX_MODE_BODY];
    u32 i, picked;

    memset(tm, 0, sizeof tm);
    mm_st32(tm + 8, 51);
    for (i = 0; i < 51; i++) {
        mm_st32(tm + 12 + 24 * i, 1);
        mm_st32(tm + 12 + 24 * i + 4, xdr_modes[i][0]);
        mm_st32(tm + 12 + 24 * i + 8, xdr_modes[i][1]);
        mm_st32(tm + 12 + 24 * i + 12, xdr_modes[i][2]);
    }
    memset(cm, 0, sizeof cm);
    mm_st32(cm + 8, 1);
    mm_color(cm + 12, 1, 1, 1, 1, 0x20);
    for (i = 0; i < sizeof want / sizeof want[0]; i++) {
        picked = 99;
        CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, want[i][0], want[i][1], want[i][2], body, &picked), 0);
        CHECK_EQ(picked, want[i][3]);
    }
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 0, 0, 60, body, &picked), 0); /* a new display: its own mode */
    CHECK_EQ(picked, 16);
    CHECK_EQ(dcpx_pick_mode_rgb(tm, sizeof tm, cm, sizeof cm, 5120, 2160, 120, body, &picked), 3);
}

TEST(guest_mode_waits_for_the_machine_of_another_display)
{
    struct dcpx_mode_peer p[DCPX_NSESS];
    struct dcpx_svc_view v = xv();
    u32 act, w, h, hz;

    memset(p, 0, sizeof p);
    p[0].linked = p[2].linked = p[0].req = p[2].req = true;
    p[0].mm_stage = p[2].mm_stage = DCPX_MM_SET;
    CHECK(dcpx_mode_turn(p, 0) && !dcpx_mode_turn(p, 2)); /* both committed at once: never none, never two */
    p[0].req = false;
    for (p[0].mm_stage = DCPX_MM_HPD; p[0].mm_stage <= DCPX_MM_MODE; p[0].mm_stage++)
        CHECK(!dcpx_mode_turn(p, 2));
    p[0].mm_stage = DCPX_MM_SET;
    CHECK(dcpx_mode_turn(p, 2));
    p[0].mm_stage = DCPX_MM_FAILED;
    CHECK(dcpx_mode_turn(p, 2));
    p[2].mm_stage = DCPX_MM_POWER; /* its own machine is not another's */
    CHECK(dcpx_mode_turn(p, 2));
    p[0].auto_due = true; /* plugged in just now: it starts by itself first */
    CHECK(!dcpx_mode_turn(p, 2));
    p[0].linked = false; /* gone or dead: nobody waits for it */
    CHECK(dcpx_mode_turn(p, 2));
    /* while the request waits, the mode that is still SET is not "already set": Windows went back, and has to ask again */
    v.req_pending = v.swap_busy = true;
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, v.width | (v.height << 16) | ((u64)v.hz << 32), &act, &w, &h, &hz), DCPF_E_BUSY);
    CHECK_EQ(act, 0);
    v.req_pending = v.swap_busy = false;
    CHECK_EQ(dcpx_svc_set_mode_decide(&v, v.width | (v.height << 16) | ((u64)v.hz << 32), &act, &w, &h, &hz), DCPF_OK);
    CHECK_EQ(act, 0);
}

/* ---- the time the attaches may take before the launch ---- */

TEST(attach_budget_bounds_the_boot)
{
    u32 spent = 0, n = 0;

    CHECK_EQ(dcpx_attach_budget_ms(0), DCPX_ATTACH_ONE_MS);
    CHECK_EQ(dcpx_attach_budget_ms(3 * 594), DCPX_ATTACH_ONE_MS); /* four good attaches never meet the bound */
    CHECK_EQ(dcpx_attach_budget_ms(DCPX_ATTACH_ALL_MS - DCPX_ATTACH_MIN_MS), DCPX_ATTACH_MIN_MS);
    CHECK_EQ(dcpx_attach_budget_ms(DCPX_ATTACH_ALL_MS - DCPX_ATTACH_MIN_MS + 1), 0);
    CHECK_EQ(dcpx_attach_budget_ms(DCPX_ATTACH_ALL_MS), 0);
    CHECK_EQ(dcpx_attach_budget_ms(0xffffffffu), 0);
    /* every display processor silent: each attach uses all it gets */
    for (u32 ms; n < DCPX_NSESS && (ms = dcpx_attach_budget_ms(spent)); n++)
        spent += ms;
    CHECK(spent <= DCPX_ATTACH_ALL_MS);
    CHECK_EQ(n, 2);
}

/* the trial of the hide plan before the attach that failed: nothing latched, the pools given back. The launch then has a complete, empty plan */
TEST(hide_plan_without_sessions_and_pools_is_complete)
{
    static struct dcpx_hide_plan p;
    struct dcpx_hide_sess s[DCPX_NSESS];
    struct dcpx_hide_env env;

    memset(s, 0, sizeof s);
    memset(&env, 0, sizeof env);
    CHECK_EQ(dcpx_hide_build(&p, s, &env), 0);
    CHECK(dcpx_hide_launch_ok(&p, 0));
    CHECK_EQ(p.nrng, 0);
    CHECK(!dcpx_hide_launch_ok(&p, 1)); /* and it never stands for a session that latched after all */
}

/* ---- 6d. the latch poll (OB_DCPX_LATCH) ---- */

#define LT_HELD 0xe00002bcu
static struct dcpf ltf;
static struct dcpx_latch lt;

static void lt_reset(void)
{
    memset(&lt, 0, sizeof lt);
    dcpf_init(&ltf, DCPF_IOVA_BASE + 7 * DCPF_SLOT_SPAN, 5120, 2880, 5120 * 4);
    CHECK_EQ(dcpf_set_gate(&ltf, dcpf_period_us(60)), DCPF_OK);
    dcpx_latch_open(&lt);
}

/* one swap in mode, visits every 500 us, each reply one visit after its question. The commit is at *now; the DCP lets the id go gone_us after it (rc before: held_rc, after:
 * gone_rc; ~0 = never). Returns commit -> done in us. */
static u32 lt_swap(u64 *now, u32 mode, u32 id, u32 gone_us, u32 held_rc, u32 gone_rc)
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u64 t0;
    u32 seq;
    u8 slot;

    dcpx_latch_arm(&lt, &ltf, mode);
    CHECK_EQ(dcpf_swap_decode(&ltf, DCPF_SLOT_GOP, 0, 0, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(dcpf_submit(&ltf, &l, slot, *now, &seq, &act), DCPF_OK);
    CHECK_EQ(dcpf_reply(&ltf, 0, id, *now), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_reply(&ltf, 0, 0, *now), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&ltf, 0, 0, *now), DCPF_ACT_NONE);
    t0 = *now;
    for (u32 i = 0; i < 1000 && ltf.st == DCPF_ST_BUSY; i++) {
        dcpx_latch_arm(&lt, &ltf, mode); /* every visit: nothing moves while the swap latches */
        if (dcpx_latch_due(&lt, &ltf, *now))
            dcpx_latch_posted(&lt, &ltf, *now);
        *now += 500;
        if (ltf.wait_posted)
            dcpx_latch_reply(&lt, &ltf, *now - t0 >= gone_us ? gone_rc : held_rc, *now);
        dcpx_latch_poll(&lt, &ltf, *now);
    }
    CHECK_EQ(ltf.st, DCPF_ST_IDLE);
    CHECK_EQ(ltf.seq_done, seq);
    return (u32)(*now - t0);
}

TEST(latch_ends_no_swap_early_before_the_proof_and_on_gone_after_it)
{
    u64 now = 1000000;

    lt_reset();
    for (u32 i = 0; i < DCPX_LATCH_PROOF; i++) {
        CHECK_EQ(lt.st, DCPX_LS_PROVING);
        CHECK(lt_swap(&now, DCPX_LM_DONE, 10 + i, 6000, LT_HELD, 0) >= dcpf_period_us(60)); /* gone at 6 ms, done by the old rule */
    }
    CHECK_EQ(lt.st, DCPX_LS_PROVEN);
    CHECK_EQ(lt.n_early, 0);
    CHECK(lt_swap(&now, DCPX_LM_DONE, 30, 6000, LT_HELD, 0) <= 7500);
    CHECK_EQ(lt.n_early, 1);
    /* later than the old rule: it waits for the DCP */
    CHECK(lt_swap(&now, DCPX_LM_DONE, 31, 20000, LT_HELD, 0) >= 20000);
    CHECK_EQ(lt.n_gone, DCPX_LATCH_PROOF + 2);
    CHECK_EQ(lt.asked, lt.answered);
    CHECK_EQ(lt.answered, lt.n_held + lt.n_gone);
    CHECK(lt.lat_min >= 6000 && lt.lat_min <= 7500);
    CHECK(lt.lat_max >= 20000 && lt.lat_max <= 21500);
    /* a new opening of the core proves again */
    dcpx_latch_open(&lt);
    CHECK(lt_swap(&now, DCPX_LM_DONE, 32, 6000, LT_HELD, 0) >= dcpf_period_us(60));
}

TEST(latch_proof_waits_for_gone_when_it_is_later_than_the_old_rule)
{
    u64 now = 1000000;

    lt_reset();
    CHECK(lt_swap(&now, DCPX_LM_DONE, 10, 24000, LT_HELD, 0) >= 24000); /* seen, not cut off at the period */
    CHECK_EQ(lt.run_ok, 1);
}

TEST(latch_answers_that_are_always_gone_prove_nothing)
{
    u64 now = 1000000;

    lt_reset();
    for (u32 i = 0; i < 3 * DCPX_LATCH_PROOF; i++)
        CHECK(lt_swap(&now, DCPX_LM_DONE, 10 + i, 0, LT_HELD, 0) >= dcpf_period_us(60));
    CHECK_EQ(lt.st, DCPX_LS_PROVING);
    CHECK_EQ(lt.n_first, 3 * DCPX_LATCH_PROOF);
}

TEST(latch_never_gone_falls_back_after_three_swaps)
{
    u64 now = 1000000;

    lt_reset(); /* the dispatcher folds every error into the held code: an op that always fails looks like this */
    for (u32 i = 0; i < DCPX_LATCH_MISS; i++)
        CHECK(lt_swap(&now, DCPX_LM_DONE, 10 + i, ~0u, LT_HELD, 0) >= DCPF_GONE_MAX_US);
    CHECK_EQ(lt.st, DCPX_LS_FAILED);
    CHECK_EQ(lt.why, DCPX_LW_MISS);
    CHECK(lt_swap(&now, DCPX_LM_DONE, 20, ~0u, LT_HELD, 0) <= dcpf_period_us(60) + 1000);
}

TEST(latch_unknown_answer_and_missing_id_are_the_old_rule)
{
    u64 now = 1000000;
    u32 d;

    lt_reset();
    for (u32 i = 0; i < DCPX_LATCH_PROOF; i++)
        lt_swap(&now, DCPX_LM_DONE, 10 + i, 6000, DCPF_WAIT_HELD, 0);
    CHECK_EQ(lt.st, DCPX_LS_PROVEN);
    d = lt_swap(&now, DCPX_LM_DONE, 20, 6000, LT_HELD, 0xe00002c2u);
    CHECK(d >= dcpf_period_us(60) && d <= dcpf_period_us(60) + 1000);
    CHECK_EQ(lt.st, DCPX_LS_FAILED);
    CHECK_EQ(lt.why, DCPX_LW_UNKNOWN);
    CHECK_EQ(lt.unknown_rc, 0xe00002c2u);
    lt_reset();
    d = lt_swap(&now, DCPX_LM_DONE, 0, 6000, LT_HELD, 0);
    CHECK(d >= dcpf_period_us(60) && d <= dcpf_period_us(60) + 1000);
    CHECK_EQ(lt.why, DCPX_LW_NOID);
    CHECK_EQ(lt.asked, 0);
}

TEST(latch_ask_and_off_keep_the_old_rule)
{
    u64 now = 1000000;
    u32 d;

    lt_reset();
    for (u32 i = 0; i < 2 * DCPX_LATCH_PROOF; i++) {
        d = lt_swap(&now, DCPX_LM_ASK, 10 + i, 6000, LT_HELD, 0);
        CHECK(d >= dcpf_period_us(60) && d <= dcpf_period_us(60) + 1000);
    }
    CHECK_EQ(lt.n_gone, 2 * DCPX_LATCH_PROOF);
    d = lt.asked;
    CHECK(lt_swap(&now, DCPX_LM_OFF, 40, 6000, LT_HELD, 0) <= dcpf_period_us(60) + 1000);
    CHECK_EQ(lt.asked, d);
    /* the switch to done proves again */
    CHECK(lt_swap(&now, DCPX_LM_DONE, 41, 6000, LT_HELD, 0) >= dcpf_period_us(60));
    CHECK_EQ(lt.run_ok, 1);
}

TEST(latch_lost_reply_stops_the_questions_until_the_core_opens_again)
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u64 now = 1000000;
    u32 seq;
    u8 slot;

    lt_reset();
    dcpx_latch_arm(&lt, &ltf, DCPX_LM_DONE);
    CHECK_EQ(dcpf_swap_decode(&ltf, DCPF_SLOT_GOP, 0, 0, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(dcpf_submit(&ltf, &l, slot, now, &seq, &act), DCPF_OK);
    (void)dcpf_reply(&ltf, 0, 5, now);
    (void)dcpf_reply(&ltf, 0, 0, now);
    (void)dcpf_reply(&ltf, 0, 0, now);
    CHECK(dcpx_latch_due(&lt, &ltf, now));
    dcpx_latch_posted(&lt, &ltf, now);
    CHECK(!dcpx_latch_lost(&lt, &ltf, now + DCPF_STEP_TIMEOUT_US - 1));
    dcpx_latch_poll(&lt, &ltf, now + 100000);
    CHECK_EQ(ltf.st, DCPF_ST_BUSY); /* never ended with a question at the DCP */
    now += DCPF_STEP_TIMEOUT_US;
    CHECK(dcpx_latch_lost(&lt, &ltf, now));
    CHECK(!dcpx_latch_lost(&lt, &ltf, now));
    dcpx_latch_poll(&lt, &ltf, now);
    CHECK_EQ(ltf.st, DCPF_ST_IDLE);
    CHECK(lt_swap(&now, DCPX_LM_DONE, 6, 6000, LT_HELD, 0) <= dcpf_period_us(60) + 1000);
    CHECK_EQ(lt.asked, 1);
    dcpx_latch_open(&lt);
    lt_swap(&now, DCPX_LM_DONE, 7, 6000, LT_HELD, 0);
    CHECK(lt.asked > 1);
}
