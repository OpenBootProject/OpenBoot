// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxsys interrupt bookkeeping (core/agx_irqg.c): per-vector counters, the ISR-to-DPC latency, the storm guard, the P-LOG lines; and the compact resource-list records (core/agx_crs.c). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_crs.h"
#include "agx_irqg.h"

static fake_os f;
static char text[16384];
static size_t tlen;

static void cap(agx_os *os, const char *fmt, ...)
{
    va_list ap;
    int n;

    (void)os;
    va_start(ap, fmt);
    n = vsnprintf(text + tlen, sizeof text - tlen, fmt, ap);
    va_end(ap);
    if (n > 0)
        tlen += (size_t)n < sizeof text - tlen ? (size_t)n : sizeof text - tlen - 1;
}

static agx_os *os_cap(void)
{
    fake_os_init(&f);
    f.os.log = cap;
    tlen = 0;
    text[0] = 0;
    return &f.os;
}

TEST(irqg_counts_work_and_spurious_per_vector) {
    struct agx_irqg g;

    agx_irqg_init(&g, 3, 0, 0);
    CHECK_EQ(g.limit, AGX_IRQG_DEF_LIMIT);
    CHECK_EQ(g.window, AGX_IRQG_DEF_WINDOW);
    CHECK_EQ(agx_irqg_isr(&g, 0, 100, 1), AGX_IRQG_OK);
    CHECK_EQ(agx_irqg_isr(&g, 0, 110, 0), AGX_IRQG_OK);
    CHECK_EQ(agx_irqg_isr(&g, 1, 120, 1), AGX_IRQG_OK);
    CHECK_EQ(g.v[0].intr, 2);
    CHECK_EQ(g.v[0].work, 1);
    CHECK_EQ(g.v[0].spurious, 1);
    CHECK_EQ(g.v[1].intr, 1);
    CHECK_EQ(g.v[2].intr, 0);
    CHECK_EQ(agx_irqg_total_intr(&g), 3);
    CHECK_EQ(agx_irqg_total_work(&g), 2);
    /* a vector outside the table reads as disabled and counts nothing */
    CHECK_EQ(agx_irqg_isr(&g, 3, 130, 1), AGX_IRQG_DISABLED);
    CHECK_EQ(agx_irqg_total_intr(&g), 3);
}

TEST(irqg_clamps_the_vector_count) {
    struct agx_irqg g;

    agx_irqg_init(&g, 99, 5, 7);
    CHECK_EQ(g.n, AGX_IRQG_MAXV);
    CHECK_EQ(g.limit, 5);
    CHECK_EQ(g.window, 7);
}

TEST(irqg_dpc_measures_the_longest_isr_to_dpc_time_of_each_vector) {
    struct agx_irqg g;

    agx_irqg_init(&g, 3, 0, 0);
    agx_irqg_isr(&g, 0, 1000, 1);
    agx_irqg_isr(&g, 0, 1100, 1); /* the second interrupt before the DPC ran: the latency is of the OLDEST one */
    agx_irqg_isr(&g, 2, 1050, 1);
    CHECK_EQ(agx_irqg_dpc(&g, 1400), 2);
    CHECK_EQ(g.v[0].max_lat, 400);
    CHECK_EQ(g.v[2].max_lat, 350);
    CHECK_EQ(g.v[0].dpc_runs, 1);
    CHECK_EQ(g.v[1].dpc_runs, 0);
    CHECK_EQ(g.dpc_total, 1);
    /* a DPC with nothing pending counts a run of the DPC, serves none, changes no maximum */
    CHECK_EQ(agx_irqg_dpc(&g, 5000), 0);
    CHECK_EQ(g.dpc_total, 2);
    CHECK_EQ(g.v[0].max_lat, 400);
    /* a later, shorter latency does not lower the maximum, a longer one raises it */
    agx_irqg_isr(&g, 0, 6000, 1);
    agx_irqg_dpc(&g, 6100);
    CHECK_EQ(g.v[0].max_lat, 400);
    agx_irqg_isr(&g, 0, 7000, 1);
    agx_irqg_dpc(&g, 7900);
    CHECK_EQ(g.v[0].max_lat, 900);
    CHECK_EQ(g.v[0].dpc_runs, 3);
}

TEST(irqg_storm_trips_after_limit_interrupts_without_work_in_one_window_and_only_once) {
    struct agx_irqg g;
    enum agx_irqg_ret r = AGX_IRQG_OK;
    unsigned n = 0;

    agx_irqg_init(&g, 3, 10, 1000);
    while (r == AGX_IRQG_OK && n < 100) {
        r = agx_irqg_isr(&g, 1, 100 + n, 0);
        n++;
    }
    CHECK_EQ(r, AGX_IRQG_STORM);
    CHECK_EQ(n, 11); /* more than 10 */
    CHECK(g.v[1].disabled);
    CHECK_EQ(g.storms, 1);
    CHECK_EQ(g.v[1].storm_t, 110);
    /* afterwards the vector counts nothing and never trips again */
    CHECK_EQ(agx_irqg_isr(&g, 1, 200, 0), AGX_IRQG_DISABLED);
    CHECK_EQ(g.v[1].intr, 11);
    CHECK_EQ(g.storms, 1);
    /* the other vectors are unaffected */
    CHECK_EQ(agx_irqg_isr(&g, 0, 210, 0), AGX_IRQG_OK);
    CHECK(!g.v[0].disabled);
}

TEST(irqg_a_vector_that_finds_work_is_never_a_storm) {
    struct agx_irqg g;

    agx_irqg_init(&g, 1, 10, 1000);
    for (unsigned i = 0; i < 5000; i++)
        CHECK_EQ(agx_irqg_isr(&g, 0, 100 + i / 8, 1), AGX_IRQG_OK); /* many interrupts in one window, all with work */
    CHECK(!g.v[0].disabled);
    CHECK_EQ(g.storms, 0);
}

TEST(irqg_one_work_interrupt_in_the_window_clears_the_storm_count_until_the_next_window) {
    struct agx_irqg g;

    agx_irqg_init(&g, 1, 10, 1000);
    for (unsigned i = 0; i < 9; i++)
        CHECK_EQ(agx_irqg_isr(&g, 0, 100 + i, 0), AGX_IRQG_OK);
    CHECK_EQ(agx_irqg_isr(&g, 0, 110, 1), AGX_IRQG_OK);
    for (unsigned i = 0; i < 50; i++)
        CHECK_EQ(agx_irqg_isr(&g, 0, 120 + i, 0), AGX_IRQG_OK); /* the window found work: no trip while it lasts */
    CHECK(!g.v[0].disabled);
    /* a new window (more than 1000 units later) with 11 empty interrupts trips */
    {
        enum agx_irqg_ret r = AGX_IRQG_OK;
        unsigned n = 0;

        while (r == AGX_IRQG_OK && n < 100)
            r = agx_irqg_isr(&g, 0, 5000 + n++, 0);
        CHECK_EQ(r, AGX_IRQG_STORM);
        CHECK_EQ(n, 11);
    }
}

TEST(irqg_interrupts_spread_over_many_windows_do_not_trip) {
    struct agx_irqg g;

    agx_irqg_init(&g, 1, 10, 1000);
    for (unsigned i = 0; i < 500; i++)
        CHECK_EQ(agx_irqg_isr(&g, 0, 100 + 2000u * i, 0), AGX_IRQG_OK); /* one empty interrupt per window */
    CHECK(!g.v[0].disabled);
    CHECK_EQ(g.v[0].spurious, 500);
}

TEST(irqg_a_clock_that_goes_backwards_restarts_the_window_instead_of_wrapping) {
    struct agx_irqg g;

    agx_irqg_init(&g, 1, 4, 1000);
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(agx_irqg_isr(&g, 0, 5000 + i, 0), AGX_IRQG_OK);
    CHECK_EQ(agx_irqg_isr(&g, 0, 10, 0), AGX_IRQG_OK); /* now < win_start: the window restarts at 10 */
    CHECK_EQ(g.v[0].win_n, 1);
}

TEST(irqg_log_lines_fit_one_record_and_carry_the_agxsys_prefix) {
    struct agx_irqg g;
    agx_os *os = os_cap();

    agx_irqg_init(&g, 3, 0, 0);
    g.v[0].vector = 40; g.v[0].raw = 140; g.v[0].role = 4; g.v[0].connected = 1;
    g.v[2].vector = 42; g.v[2].raw = 142; g.v[2].role = 3;
    agx_irqg_isr(&g, 0, 1000, 1);
    agx_irqg_dpc(&g, 1500); /* 500 units of 100 ns = 50 us */
    for (unsigned i = 0; i < 3; i++)
        agx_irqg_log_vec(&g, i, 100, os);
    agx_irqg_log_total(&g, 100, os);
    CHECK(strstr(text, "agxsys: irq[0] vec 40 raw 140 role 4 connected: isr 1 work 1 spurious 0 dpc 1 maxlat 50 us\n") != NULL);
    CHECK(strstr(text, "agxsys: irq[1] vec 0 raw 0 role 0 not connected: isr 0") != NULL);
    CHECK(strstr(text, "agxsys: irq total: 3 vector(s), isr 1 work 1, dpc runs 1, storms 0 (limit 256 per 100000 us), longest isr-to-dpc 50 us\n") != NULL);
    /* every line is at most one P-LOG record (183 characters + the newline) */
    for (const char *p = text; *p;) {
        const char *e = strchr(p, '\n');

        CHECK(e != NULL && (size_t)(e - p) <= 183);
        CHECK(strncmp(p, "agxsys:", 7) == 0);
        p = e + 1;
    }
}

TEST(irqg_log_line_of_a_stopped_vector_says_so) {
    struct agx_irqg g;
    agx_os *os = os_cap();

    agx_irqg_init(&g, 1, 2, 1000);
    g.v[0].connected = 1;
    agx_irqg_isr(&g, 0, 1, 0);
    agx_irqg_isr(&g, 0, 2, 0);
    CHECK_EQ(agx_irqg_isr(&g, 0, 3, 0), AGX_IRQG_STORM);
    agx_irqg_log_vec(&g, 0, 100, os);
    CHECK(strstr(text, "STORM-STOPPED: isr 3 work 0 spurious 3 dpc 0 maxlat 0 us, poll serves it") != NULL);
    agx_irqg_log_total(&g, 100, os);
    CHECK(strstr(text, "storms 1") != NULL);
}

/* ---- the resource-list records ---- */

static struct agx_crs_pair mem(uint64_t tr_start, uint64_t tr_len, uint64_t raw_start, uint64_t raw_len)
{
    struct agx_crs_pair p;

    memset(&p, 0, sizeof p);
    p.tr.type = p.raw.type = AGX_CRS_MEMORY;
    p.tr.start = tr_start;
    p.tr.len = tr_len;
    p.raw.start = raw_start;
    p.raw.len = raw_len;
    return p;
}

static struct agx_crs_pair irq(uint32_t tv, uint32_t tl, uint64_t ta, uint32_t rv, uint32_t rl, uint64_t ra, uint32_t flags, uint32_t share)
{
    struct agx_crs_pair p;

    memset(&p, 0, sizeof p);
    p.tr.type = p.raw.type = AGX_CRS_INTERRUPT;
    p.tr.vector = tv; p.tr.level = tl; p.tr.affinity = ta;
    p.raw.vector = rv; p.raw.level = rl; p.raw.affinity = ra;
    p.tr.flags = p.raw.flags = flags;
    p.tr.share = p.raw.share = share;
    return p;
}

TEST(crs_the_gpu0_node_is_one_record_with_translated_and_raw_forms) {
    char rec[8][AGX_CRS_REC];
    struct agx_crs_pair p[4] = {mem(0x2300000000ull, 0x3fdc000, 0x2300000000ull, 0x3fdc000), irq(0x61, 8, 0xffff, 140, 0, 0, 1, 0), irq(0x62, 8, 0xffff, 141, 0, 0, 1, 0),
                                irq(0x63, 8, 0xffff, 142, 0, 0, 3, 0)};
    unsigned n = agx_crs_format(p, 4, "start", rec, 8);

    CHECK_EQ(n, 1);
    CHECK_STR(rec[0], "agxsys: crs start M0 0x2300000000+0x3fdc000 I1 v97/140 L8/0 a0xffff/0x0 f0x1 s0 g0 I2 v98/141 L8/0 a0xffff/0x0 f0x1 s0 g0 I3 v99/142 L8/0 a0xffff/0x0 f0x3 s0 g0");
    CHECK(strlen(rec[0]) <= 183);
}

TEST(crs_a_long_list_continues_in_the_next_record_and_a_cut_says_how_many_are_left) {
    char rec[8][AGX_CRS_REC];
    struct agx_crs_pair p[8];
    unsigned n;

    for (unsigned i = 0; i < 8; i++)
        p[i] = irq(100 + i, 8, 0xffff, 140 + i, 0, 0, 1, 0);
    n = agx_crs_format(p, 8, "summary", rec, 8);
    CHECK(n >= 2 && n <= 3);
    CHECK(strncmp(rec[0], "agxsys: crs summary I0 ", 23) == 0);
    CHECK(strstr(rec[n - 1], "I7 ") != NULL);
    for (unsigned i = 0; i < n; i++)
        CHECK(strlen(rec[i]) <= 183);
    /* only one record allowed: the items that did not fit are counted */
    n = agx_crs_format(p, 8, "summary", rec, 1);
    CHECK_EQ(n, 1);
    CHECK(strstr(rec[0], " more") != NULL);
    CHECK(strlen(rec[0]) <= 183);
    CHECK_EQ(agx_crs_format(p, 0, "x", rec, 8), 0);
    CHECK_EQ(agx_crs_format(p, 8, "x", rec, 0), 0);
}

TEST(crs_other_resource_types_print_their_type) {
    char rec[8][AGX_CRS_REC];
    struct agx_crs_pair p;

    memset(&p, 0, sizeof p);
    p.tr.type = 3;
    p.raw.type = 3;
    CHECK_EQ(agx_crs_format(&p, 1, "start", rec, 8), 1);
    CHECK_STR(rec[0], "agxsys: crs start X0 t3");
}

TEST(crs_log_writes_one_line_per_record) {
    agx_os *os = os_cap();
    struct agx_crs_pair p[2] = {mem(0x1000, 0x2000, 0x1000, 0x2000), irq(5, 6, 7, 5, 6, 7, 0, 1)};

    CHECK_EQ(agx_crs_log(os, "start", p, 2), 1);
    CHECK_STR(text, "agxsys: crs start M0 0x1000+0x2000 I1 v5 L6 a0x7 f0x0 s1 g0\n");
}
