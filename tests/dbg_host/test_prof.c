// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The pure parts of the EL2 profiler: ring indexing, the jittered period and the tick schedule (el2_prof.h), and the monitor's base64, dump fit
 * and guest stage-1 walk (dbg_prof_core.c). */
#include "dbg_test.h"
#include "el2_prof.h"
#include "dbg/dbg_prof_core.h"
#include <string.h>

TEST(prof_ring_index)
{
    CHECK_EQ(el2_prof_slot(0, 4), 0);
    CHECK_EQ(el2_prof_slot(3, 4), 3);
    CHECK(el2_prof_slot(4, 4) < 0);
    CHECK(el2_prof_slot(~0ULL, 4) < 0);
    CHECK(el2_prof_slot(0, 0) < 0);
    CHECK_EQ(el2_prof_kept(3, 4), 3);
    CHECK_EQ(el2_prof_kept(9, 4), 4);
    CHECK_EQ(el2_prof_overrun(3, 4), 0);
    CHECK_EQ(el2_prof_overrun(9, 4), 5);
    CHECK_EQ(el2_prof_cap(8 << 20, EL2_PROF_REC_BASE), 262144);
    CHECK_EQ(el2_prof_cap(8 << 20, EL2_PROF_REC_INSN), 131072);
    CHECK_EQ(el2_prof_cap(100, 0), 0);
    CHECK_EQ(el2_prof_cap(31, 32), 0);
}

TEST(prof_period_jitter)
{
    u32 s = 0, lo = ~0u, hi = 0;

    for (int i = 0; i < 100000; i++) {
        u64 p = el2_prof_period(24000000, 1000, el2_prof_rand(&s));

        lo = p < lo ? (u32)p : lo;
        hi = p > hi ? (u32)p : hi;
    }
    CHECK_EQ(lo, 24000 - 1500);
    CHECK_EQ(hi, 24000 + 1500);
    CHECK_EQ(el2_prof_period(10, 1000, 7), 1); /* never 0 */
    CHECK_EQ(el2_prof_period(24000000, 0, 0), 24000000 - 1500000);
    s = 0;
    CHECK(el2_prof_rand(&s) != 0 && s != 0);
}

TEST(prof_schedule_keeps_service_cadence)
{
    const u64 svc = 240000, per = 24000;
    u64 due = 0, next, cval = 1000000;
    u32 services = 0;

    for (int i = 0; i < 1000; i++) {
        services += el2_prof_schedule(cval, cval + 10, per, svc, &due, &next);
        CHECK_EQ(next, cval + per);
        cval = next;
    }
    CHECK_EQ(services, 100); /* the 10 ms work every tenth 1 ms tick */
}

TEST(prof_schedule_skips_missed_ticks)
{
    u64 due = 0, next;

    CHECK(el2_prof_schedule(1000, 1000, 100, 1000, &due, &next));
    CHECK_EQ(due, 2000);
    /* 50 periods late: one tick now, the next one period after now, the service from cval on */
    CHECK(el2_prof_schedule(1100, 6100, 100, 1000, &due, &next) == false);
    CHECK_EQ(next, 6200);
    CHECK(el2_prof_schedule(6200, 6200, 100, 1000, &due, &next));
    CHECK_EQ(due, 7200);
}

TEST(prof_b64)
{
    char o[64];

    CHECK_EQ(dbg_b64_encode((const u8 *)"", 0, o), 0);
    CHECK_STR(o, "");
    dbg_b64_encode((const u8 *)"f", 1, o);
    CHECK_STR(o, "Zg==");
    dbg_b64_encode((const u8 *)"fo", 2, o);
    CHECK_STR(o, "Zm8=");
    dbg_b64_encode((const u8 *)"foobar", 6, o);
    CHECK_STR(o, "Zm9vYmFy");
    {
        const u8 b[] = {0xff, 0xfe, 0x00, 0x80};

        CHECK_EQ(dbg_b64_encode(b, 4, o), 8);
        CHECK_STR(o, "//4AgA==");
    }
}

TEST(prof_dump_fit)
{
    u32 l32 = dbg_prof_line_len(3, 32), l64 = dbg_prof_line_len(3, 64);

    CHECK_EQ(l32, 2 + 8 + 1 + 128 + 1);
    CHECK_EQ(l64, 2 + 8 + 1 + 256 + 1);
    CHECK_EQ(dbg_prof_dump_fit(160, 160, 32), 0);
    CHECK_EQ(dbg_prof_dump_fit(160 + l32, 160, 32), 3);
    CHECK_EQ(dbg_prof_dump_fit(160 + l32 - 1, 160, 32), 2); /* a two-record line is shorter */
    CHECK_EQ(dbg_prof_dump_fit(160 + 10 * l64 + dbg_prof_line_len(1, 64), 160, 64), 31);
    CHECK_EQ(dbg_prof_dump_fit(1000, 160, 0), 0);
}

/* A fake physical memory of 64 pages from PA 0x10000 for the walker. */
#define FAKE_BASE 0x10000ULL
static u64 fake[64 * 512];
static int fake_reads;

static int fake_rd(void *ctx, u64 pa, u64 *v)
{
    fake_reads++;
    if (pa < FAKE_BASE || pa + 8 > FAKE_BASE + sizeof fake || (pa & 7))
        return -1;
    *v = fake[(pa - FAKE_BASE) / 8];
    return 0;
}

static void set(u64 pa, u64 v)
{
    fake[(pa - FAKE_BASE) / 8] = v;
}

#define PG(n) (FAKE_BASE + (u64)(n) * 4096)
#define TCR48 16ULL /* T0SZ 16, TG0 4 KiB */

TEST(prof_walk_4k)
{
    u64 va = 0x00007ff612345678ULL, pa = 0;
    int level;

    memset(fake, 0, sizeof fake);
    set(PG(0) + ((va >> 39) & 0x1ff) * 8, PG(1) | 3);
    set(PG(1) + ((va >> 30) & 0x1ff) * 8, PG(2) | 3);
    set(PG(2) + ((va >> 21) & 0x1ff) * 8, PG(3) | 3);
    set(PG(3) + ((va >> 12) & 0x1ff) * 8, 0x0040000012345000ULL | 0x400 | 3); /* UXN and AF set: only the OA is used */
    CHECK_EQ(dbg_prof_s1_walk(PG(0) | (0x55ULL << 48) | 1, TCR48, va, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_OK);
    CHECK_EQ(pa, 0x12345678ULL);
    CHECK_EQ(level, 3);
    /* the neighbour page has no descriptor */
    CHECK_EQ(dbg_prof_s1_walk(PG(0), TCR48, va + 4096, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_INVALID);
    CHECK_EQ(level, 3);
    /* a 2 MiB block at level 2 */
    set(PG(2) + (((va >> 21) & 0x1ff) + 1) * 8, 0x80000000ULL | 0x401);
    CHECK_EQ(dbg_prof_s1_walk(PG(0), TCR48, va + (2 << 20), fake_rd, NULL, &pa, &level), DBG_PROF_WALK_OK);
    CHECK_EQ(pa, 0x80000000ULL | ((va + (2 << 20)) & 0x1fffff));
    CHECK_EQ(level, 2);
    /* a table outside the fake memory: the reader refuses */
    set(PG(1) + (((va >> 30) & 0x1ff) + 1) * 8, 0x7000000000ULL | 3);
    CHECK_EQ(dbg_prof_s1_walk(PG(0), TCR48, va + (1ULL << 30), fake_rd, NULL, &pa, &level), DBG_PROF_WALK_READ);
    CHECK_EQ(level, 2);
    /* a level-3 descriptor of type block is reserved */
    set(PG(3) + (((va >> 12) & 0x1ff) + 2) * 8, 0x12000000ULL | 1);
    CHECK_EQ(dbg_prof_s1_walk(PG(0), TCR48, va + 8192, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_INVALID);
}

TEST(prof_walk_limits)
{
    u64 pa;
    int level;

    fake_reads = 0;
    CHECK_EQ(dbg_prof_s1_walk(PG(0), TCR48 | (2ULL << 14), 0x1000, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_GRANULE);
    CHECK_EQ(dbg_prof_s1_walk(PG(0), TCR48, 1ULL << 48, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_RANGE);
    CHECK_EQ(dbg_prof_s1_walk(PG(0), TCR48, 0xffff800000000000ULL, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_RANGE);
    CHECK_EQ(dbg_prof_s1_walk(PG(0), 0, 0x1000, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_RANGE);
    CHECK_EQ(fake_reads, 0);
    /* a 39-bit space starts at level 1 */
    memset(fake, 0, sizeof fake);
    set(PG(0) + 1 * 8, PG(1) | 3);
    set(PG(1) + 2 * 8, PG(2) | 3);
    set(PG(2) + 3 * 8, 0x55555000ULL | 3);
    CHECK_EQ(dbg_prof_s1_walk(PG(0), 25, (1ULL << 30) | (2ULL << 21) | (3ULL << 12) | 0x10, fake_rd, NULL, &pa, &level), DBG_PROF_WALK_OK);
    CHECK_EQ(pa, 0x55555010ULL);
    CHECK_EQ(fake_reads, 3);
}

TEST(prof_reply_cap)
{
    CHECK_EQ(dbg_prof_reply_room(65531), DBG_PROF_REPLY_MAX);
    CHECK_EQ(dbg_prof_reply_room(1000), 1000);
    /* what one capped reply carries: the counts the docs and tools/prof/prof.py dump-cmds use */
    CHECK_EQ(dbg_prof_dump_fit(dbg_prof_reply_room(65531), 160, EL2_PROF_REC_BASE), 259);
    CHECK_EQ(dbg_prof_dump_fit(dbg_prof_reply_room(65531), 160, EL2_PROF_REC_INSN), 135);
    /* the text of a full reply stays inside the cap: header and end line within the reserve */
    CHECK(86 * dbg_prof_line_len(3, 32) + dbg_prof_line_len(1, 32) + 160 <= DBG_PROF_REPLY_MAX);
}
