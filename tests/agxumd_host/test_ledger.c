// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* NATIVE-PERF S0: the UMD perf ledger (agxumd_ledger.h, kept in agxumd_skip.c): counters, the AGXPERF line, the periodic gate; and the LAT3 coupling in agxumd_front.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agxumd_ledger.h"
#include "agxumd_lat3.h"

static unsigned long long field(const char *line, const char *key, int part)
{
    char pat[96];
    const char *p;

    snprintf(pat, sizeof pat, " %s=", key);
    p = strstr(line, pat);
    if (!p)
        return (unsigned long long)-1;
    p += strlen(pat);
    while (part-- > 0) {
        p = strchr(p, '/');
        if (!p)
            return (unsigned long long)-1;
        p++;
    }
    return strtoull(p, NULL, 10);
}

static void reset(void)
{
    memset(&g_agx_ul, 0, sizeof g_agx_ul);
    g_agx_ul.on = 1;
}

TEST(an_idle_ledger_is_a_line_of_zeros)
{
    char b[1900];

    reset();
    CHECK(agx_ul_format(b, sizeof b, 99, 1000000) > 0);
    CHECK(strncmp(b, "AGXPERF v1 pid=99 flush=0 ops=0 passes=0 ecl_us=0 ", 49) == 0);
    CHECK_EQ(field(b, "retw", 0), 0);
    CHECK(strstr(b, " fr.") == NULL);
}

TEST(events_flushes_and_ecl_add_up_and_ticks_become_us)
{
    char b[1900];
    const unsigned long long hz = 10000000;   /* 10 MHz: 10 ticks = 1 us */

    reset();
    agx_ul_add(AGX_ULE_RETWIDDLE, 2000, 4096);
    agx_ul_add(AGX_ULE_RETWIDDLE, 3000, 2048);
    agx_ul_add(AGX_ULE_VPBLT, 100000, 1920 * 1080);
    agx_ul_add(AGX_ULE_VPREFUSED, 0, 0);
    agx_ul_add(AGX_ULE_MAPRD, 50, 0);
    agx_ul_add(AGX_ULE_CPUCOPY, 10, 0);
    agx_ul_add(AGX_ULE_UPDATE, 70, 0);
    agx_ul_add(AGX_ULE_MAPWR, 90, 0);
    agx_ul_add(99, 1, 1);                     /* out of range: nothing */
    agx_ul_flush(0, "flush", 10, 2);
    agx_ul_flush(1, "present", 4, 1);
    agx_ul_flush(1, "present", 6, 3);
    agx_ul_flush(99, "x", 0, 0);              /* clamped into the last reason cell */
    agx_ul_ecl(100000, 40000, 20000, 10000, 5000, 3000, 7, 3u << 20, 2, 9000);
    agx_ul_ecl(100000, 40000, 20000, 10000, 5000, 3000, 3, 1u << 20, 1, 1000);
    CHECK(agx_ul_format(b, sizeof b, 7, hz) > 0);
    CHECK_EQ(field(b, "flush", 0), 4);
    CHECK_EQ(field(b, "ops", 0), 20);
    CHECK_EQ(field(b, "passes", 0), 6);
    CHECK_EQ(field(b, "ecl_us", 0), 20000);
    CHECK_EQ(field(b, "build_us", 0), 8000);
    CHECK_EQ(field(b, "place_us", 0), 4000);
    CHECK_EQ(field(b, "submit_us", 0), 2000);
    CHECK_EQ(field(b, "wait_us", 0), 1000);
    CHECK_EQ(field(b, "lock_us", 0), 600);
    CHECK_EQ(field(b, "locks", 0), 10);
    CHECK_EQ(field(b, "subs", 0), 3);
    CHECK_EQ(field(b, "poolkib", 0), 4096);
    CHECK_EQ(field(b, "gap_us", 0), 1000);
    CHECK_EQ(field(b, "retw", 0), 2);
    CHECK_EQ(field(b, "retw", 1), 500);
    CHECK_EQ(field(b, "retw", 2), 6);          /* 6144 texels >> 10 */
    CHECK_EQ(field(b, "vpblt", 0), 1);
    CHECK_EQ(field(b, "vpblt", 1), 10000);
    CHECK_EQ(field(b, "vpblt", 2), 2025);
    CHECK_EQ(field(b, "vprefused", 0), 1);
    CHECK_EQ(field(b, "maprd", 1), 5);
    CHECK_EQ(field(b, "mapwr", 1), 9);
    CHECK_EQ(field(b, "cpucopy", 1), 1);
    CHECK_EQ(field(b, "update", 1), 7);
    CHECK_EQ(field(b, "fr.flush", 0), 1);
    CHECK_EQ(field(b, "fr.present", 0), 2);
    CHECK_EQ(field(b, "fr.x", 0), 1);          /* reason 99 clamped into the last cell, named by its first caller */
}

TEST(the_line_fits_and_a_small_buffer_gives_nothing)
{
    char b[1900], tiny[40];

    reset();
    for (unsigned i = 0; i < AGX_UL_REASONS; i++)
        agx_ul_flush(i, "a_reason_name", ~0ull >> 8, ~0ull >> 8);
    for (unsigned e = 0; e < AGX_ULE_N; e++)
        agx_ul_add(e, ~0ull >> 8, ~0ull >> 8);
    agx_ul_ecl(~0ull >> 8, ~0ull >> 8, ~0ull >> 8, ~0ull >> 8, ~0ull >> 8, ~0ull >> 8, ~0ull >> 8, ~0ull >> 8, ~0ull >> 8, ~0ull >> 8);
    CHECK(agx_ul_format(b, sizeof b, 4000000000ul, 24000000) > 0);
    CHECK(strlen(b) < 1800);                   /* agx_skip_emit's buffer class; the lat3 line writer holds 2048 */
    CHECK_EQ(agx_ul_format(tiny, sizeof tiny, 1, 1000), 0);
    CHECK_EQ(agx_ul_format(tiny, 0, 1, 1000), 0);
}

TEST(the_generation_moves_and_the_periodic_gate_spaces_the_lines)
{
    const unsigned long long hz = 1000;

    reset();
    CHECK_EQ(agx_ul_generation(), 0);
    agx_ul_add(AGX_ULE_UPDATE, 1, 0);
    CHECK(agx_ul_generation() > 0);
    CHECK_EQ(agx_ul_due(5000, hz), 1);          /* the first one is always due */
    CHECK_EQ(agx_ul_due(5000 + 1999, hz), 0);   /* AGX_UL_PERIOD_MS = 2000 */
    CHECK_EQ(agx_ul_due(5000 + 2000, hz), 1);
    CHECK_EQ(agx_ul_due(7000 + 100, hz), 0);
}

TEST(the_switch_off_is_the_default_and_a_site_costs_nothing)
{
    memset(&g_agx_ul, 0, sizeof g_agx_ul);
    g_agx_ul.on = -1;
    CHECK(!AGX_UL_ON());
    CHECK_EQ(AGX_UL_T0(), 0);
    AGX_UL_END(AGX_ULE_UPDATE, 0, 5);           /* t0 = 0: nothing is added */
    CHECK_EQ(agx_ul_generation(), 0);
    g_agx_ul.on = 0;
    CHECK(!AGX_UL_ON());
}

/* the LAT3 coupling: with the ledger on and LatLog off the stamps run, the flush's stages are added and no LAT3 line is written; with both on the line is written too */
static int g_lines;
static void cap(const char *line)
{
    (void)line;
    g_lines++;
}

/* one flush as the LAT3 hooks see it: the knobs are read at the first enter (env in the host tests) */
static int agx_ledger_test_lat3(int ledger_env, int lat_env, int *lines, unsigned long long *build_ticks)
{
    char v[2] = {0, 0};

    v[0] = (char)('0' + ledger_env);
    setenv("AGXUMD_LEDGER", v, 1);
    v[0] = (char)('0' + lat_env);
    setenv("AGXUMD_LATLOG", v, 1);
    g_agx_lat3.on = -1;
    g_agx_lat3.quiet = 0;
    g_agx_lat3.frames = 0;
    g_agx_lat3.emit = cap;
    g_lines = 0;
    agx_lat3_enter();
    if (g_agx_lat3.on > 0) {                    /* the stamps of a flush: build 500 + 200, place 100, three submissions */
        g_agx_lat3.gen_scene = 500;
        g_agx_lat3.gen_image = 200;
        g_agx_lat3.gen_place = 100;
        g_agx_lat3.subs = 3;
    }
    agx_lat3_exit(NULL, NULL);
    *lines = g_lines;
    *build_ticks = g_agx_ul.build;
    g_agx_lat3.emit = NULL;
    unsetenv("AGXUMD_LEDGER");
    unsetenv("AGXUMD_LATLOG");
    g_agx_lat3.on = -1;
    return 0;
}

TEST(lat3_coupling_adds_the_stages_and_keeps_the_line_off_without_latlog)
{
    int lines = 0;
    unsigned long long build = 0;

    reset();
    g_agx_ul.on = -1;
    CHECK_EQ(agx_ledger_test_lat3(0, 0, &lines, &build), 0);
    CHECK_EQ(lines, 0);
    CHECK(!AGX_UL_ON());
    CHECK_EQ(g_agx_ul.subs, 0);                 /* nothing was taken: byte-equal behaviour at the default */
    reset();
    g_agx_ul.on = -1;
    CHECK_EQ(agx_ledger_test_lat3(1, 0, &lines, &build), 0);
    CHECK(AGX_UL_ON());
    CHECK_EQ(lines, 0);                         /* quiet */
    CHECK_EQ(build, 700);                       /* scene 500 + image 200 */
    CHECK_EQ(g_agx_ul.subs, 3);
    reset();
    g_agx_ul.on = -1;
    CHECK_EQ(agx_ledger_test_lat3(1, 1, &lines, &build), 0);
    CHECK_EQ(lines, 1);
    reset();
    g_agx_ul.on = -1;
    CHECK_EQ(agx_ledger_test_lat3(0, 1, &lines, &build), 0);
    CHECK(!AGX_UL_ON());
    CHECK_EQ(lines, 1);                         /* LatLog alone is as before */
}
