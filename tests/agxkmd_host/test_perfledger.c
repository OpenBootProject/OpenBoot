// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* NATIVE-PERF S0: the pure KMD perf ledger (core/agx_perfledger.c): slots, sums, histograms, the line formats. */
#include <stdint.h>
#include <string.h>
#include "agx_test.h"
#include "agx_perfledger.h"

static struct agx_pl_job job(void)
{
    struct agx_pl_job j;

    memset(&j, 0, sizeof j);
    for (unsigned i = 0; i < AGX_PLS_N; i++)
        j.us[i] = AGX_PL_NA;
    j.pstate = 0xffffffffu;
    j.powered = 0xffffffffu;
    return j;
}

TEST(buckets_are_log2_and_saturate) {
    CHECK_EQ(agx_pl_bucket(0), 0);
    CHECK_EQ(agx_pl_bucket(1), 1);
    CHECK_EQ(agx_pl_bucket(2), 2);
    CHECK_EQ(agx_pl_bucket(3), 2);
    CHECK_EQ(agx_pl_bucket(4), 3);
    CHECK_EQ(agx_pl_bucket(1023), 10);
    CHECK_EQ(agx_pl_bucket(1024), 11);
    CHECK_EQ(agx_pl_bucket(262143), 18);
    CHECK_EQ(agx_pl_bucket(262144), 19);
    CHECK_EQ(agx_pl_bucket(~0ull), 19);
}

TEST(slots_find_reuse_and_evict) {
    static struct agx_pl pl;
    struct agx_pl_proc *a, *b;

    agx_pl_init(&pl);
    a = agx_pl_slot(&pl, 100, "dwm.exe");
    CHECK(a != NULL && a->used && a->pid == 100);
    CHECK(agx_pl_slot(&pl, 100, "dwm.exe") == a);
    a->jobs = 7;
    /* the pid comes back as another program: a new, empty process in the same slot */
    b = agx_pl_slot(&pl, 100, "explorer.exe");
    CHECK(b == a);
    CHECK_EQ(a->jobs, 0);
    CHECK_STR(a->img, "explorer.exe");
    CHECK(agx_pl_find(&pl, 100, "explorer.exe") == a);
    CHECK(agx_pl_find(&pl, 100, "dwm.exe") == NULL);
    CHECK(agx_pl_find(&pl, 555, "explorer.exe") == NULL);
    /* a name with spaces / '=' / nothing stays one token */
    b = agx_pl_slot(&pl, 101, "a b=c");
    CHECK_STR(b->img, "a_b_c");
    b = agx_pl_slot(&pl, 102, "");
    CHECK_STR(b->img, "unknown");
    b = agx_pl_slot(&pl, 103, NULL);
    CHECK_STR(b->img, "unknown");
    /* fill every slot, give pid 100 many jobs: the one with the fewest jobs is taken over */
    for (uint32_t pid = 200; pid < 200 + AGX_PL_PROCS; pid++) {
        struct agx_pl_proc *p = agx_pl_slot(&pl, pid, "t.exe");

        p->jobs = 5;
    }
    CHECK(pl.evicted > 0);
    a = agx_pl_slot(&pl, 100, "explorer.exe");
    a->jobs = 1000;
    b = agx_pl_slot(&pl, 9999, "new.exe");
    CHECK(b != a);
    CHECK_EQ(agx_pl_slot(&pl, 100, "explorer.exe")->jobs, 1000);
    /* a long image name is cut to the field */
    b = agx_pl_slot(&pl, 7777, "averyveryveryverylongimagename_that_does_not_fit.exe");
    CHECK_EQ(strlen(b->img), AGX_PL_NAME - 1);
}

TEST(a_job_adds_sums_max_hist_and_skips_na) {
    static struct agx_pl pl;
    struct agx_pl_proc *p;
    struct agx_pl_job j = job();

    agx_pl_init(&pl);
    p = agx_pl_slot(&pl, 5, "dwm.exe");
    j.us[AGX_PLS_CACHE0] = 300;
    j.us[AGX_PLS_D3] = 1500;
    j.us[AGX_PLS_TOTAL] = 2000;
    j.c0_bytes = 31u << 20;
    j.c1_bytes = 2048;
    j.passes = 1;
    j.pstate = 5;
    j.powered = 1;
    agx_pl_job(p, &j);
    j.us[AGX_PLS_CACHE0] = 100;
    j.us[AGX_PLS_D3] = AGX_PL_NA; /* the stamps were not found for this one */
    j.passes = 4;
    j.pstate = 40; /* above the table: the last cell */
    j.powered = 0;
    agx_pl_job(p, &j);
    CHECK_EQ(p->jobs, 2);
    CHECK_EQ(p->passes, 5);
    CHECK_EQ(p->chains, 1);
    CHECK_EQ(p->c0_bytes, 2ull * (31u << 20));
    CHECK_EQ(p->st[AGX_PLS_CACHE0].n, 2);
    CHECK_EQ(p->st[AGX_PLS_CACHE0].sum_us, 400);
    CHECK_EQ(p->st[AGX_PLS_CACHE0].max_us, 300);
    CHECK_EQ(p->st[AGX_PLS_D3].n, 1);
    CHECK_EQ(p->st[AGX_PLS_DDI_THR].n, 0);
    CHECK_EQ(p->st[AGX_PLS_CACHE0].hist[agx_pl_bucket(300)], 1);
    CHECK_EQ(p->st[AGX_PLS_CACHE0].hist[agx_pl_bucket(100)], 1);
    CHECK_EQ(p->pstate[5], 1);
    CHECK_EQ(p->pstate[AGX_PL_PSTATES - 1], 1);
    CHECK_EQ(p->powered, 1);
}

TEST(the_lines_have_the_documented_form) {
    static struct agx_pl pl;
    struct agx_pl_proc *p;
    struct agx_pl_job j = job();
    char b[512];

    agx_pl_init(&pl);
    p = agx_pl_slot(&pl, 1234, "dwm.exe");
    j.us[AGX_PLS_DDI_THR] = 12;
    j.us[AGX_PLS_CACHE0] = 320;
    j.us[AGX_PLS_TOTAL] = 1100;
    j.c0_bytes = 4096;
    j.pstate = 7;
    j.powered = 1;
    agx_pl_job(p, &j);
    agx_pl_job(p, &j);
    CHECK(agx_pl_fmt_head(p, b, sizeof b) > 0);
    CHECK_STR(b, "PL v1 pid=1234 img=dwm.exe jobs=2 passes=2 chains=0 c0kib=8 c1kib=0 pst=7:2 pow=2");
    agx_pl_fmt_stages(p, 1, b, sizeof b);
    CHECK_STR(b, "PL v1 pid=1234 s1 ddi_thr=2:24:12 cache0=2:640:320 prepare=0:0:0 kick_ta=0:0:0");
    agx_pl_fmt_stages(p, 2, b, sizeof b);
    CHECK_STR(b, "PL v1 pid=1234 s2 ta=0:0:0 ta_3d=0:0:0 d3=0:0:0 end_seen=0:0:0");
    agx_pl_fmt_stages(p, 3, b, sizeof b);
    CHECK_STR(b, "PL v1 pid=1234 s3 cache1=0:0:0 report=0:0:0 total=2:2200:1100");
    CHECK_EQ(agx_pl_fmt_stages(p, 4, b, sizeof b), 0);
    CHECK(agx_pl_fmt_hist(p, AGX_PLS_CACHE0, b, sizeof b) > 0);
    CHECK_STR(b, "PLH v1 pid=1234 cache0 9:2");   /* 320 us: floor(log2) 8 + 1 */
    CHECK_EQ(agx_pl_fmt_hist(p, AGX_PLS_D3, b, sizeof b), 0); /* nothing sampled: no line */
    /* no pstate seen: a dash; a tiny buffer is cut, terminated and never overrun */
    memset(p->pstate, 0, sizeof p->pstate);
    agx_pl_fmt_head(p, b, sizeof b);
    CHECK(strstr(b, " pst=- pow=2") != NULL);
    memset(b, 'x', sizeof b);
    agx_pl_fmt_head(p, b, 10);
    CHECK_EQ(strlen(b), 9);
    CHECK_EQ(b[10], 'x');
    CHECK_EQ(agx_pl_fmt_head(p, b, 0), 0);   /* no room: nothing written */
}

TEST(the_longest_head_and_hist_fit_a_log_line) {
    static struct agx_pl pl;
    struct agx_pl_proc *p;
    char b[512];

    agx_pl_init(&pl);
    p = agx_pl_slot(&pl, 4000000000u, "averyveryveryverylongimag");
    p->jobs = p->passes = p->chains = 1ull << 40;   /* 10^12 jobs is years of dwm */
    p->c0_bytes = p->c1_bytes = 1ull << 50;
    for (unsigned i = 0; i < AGX_PL_PSTATES; i++)
        p->pstate[i] = 400000000u;
    p->powered = 1ull << 40;
    CHECK(agx_pl_fmt_head(p, b, sizeof b) < 399);   /* agx_log's text[400] */
    for (unsigned i = 0; i < AGX_PL_BUCKETS; i++)
        p->st[AGX_PLS_D3].hist[i] = 4000000000u;
    p->st[AGX_PLS_D3].n = 1;
    CHECK(agx_pl_fmt_hist(p, AGX_PLS_D3, b, sizeof b) < 399);
    p->st[AGX_PLS_DDI_THR].n = p->st[AGX_PLS_DDI_THR].sum_us = p->st[AGX_PLS_DDI_THR].max_us = ~0ull;
    p->st[AGX_PLS_CACHE0] = p->st[AGX_PLS_PREPARE] = p->st[AGX_PLS_KICK_TA] = p->st[AGX_PLS_DDI_THR];
    CHECK(agx_pl_fmt_stages(p, 1, b, sizeof b) < 399);
}

/* A3: the 24-byte image name of a slot is copied whole; the bytes behind the NUL must be zero, not what the stack held */
static __attribute__((noinline)) void poison_stack(void)
{
    volatile unsigned char b[8192];

    memset((void *)b, 0xAA, sizeof b);
}

TEST(slot_image_names_carry_no_stack_bytes_behind_the_nul) {
    static struct agx_pl pl;
    struct agx_pl_proc *p;

    memset(&pl, 0, sizeof pl);
    poison_stack();
    p = agx_pl_slot(&pl, 7, "ab");
    CHECK(p != NULL);
    for (unsigned i = 2; p && i < sizeof p->img; i++)
        CHECK_EQ(p->img[i], 0);
    poison_stack();
    p = agx_pl_slot(&pl, 7, "cde");              /* the same pid with another image: the number was reused */
    CHECK(p != NULL);
    for (unsigned i = 3; p && i < sizeof p->img; i++)
        CHECK_EQ(p->img[i], 0);
    poison_stack();
    p = agx_pl_slot(&pl, 8, "");                 /* "unknown" */
    CHECK(p != NULL);
    for (unsigned i = 7; p && i < sizeof p->img; i++)
        CHECK_EQ(p->img[i], 0);
}
