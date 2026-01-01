// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor binding of `agxpwr` (dbg_mon.c under AGX_PWRPROBE, task A9-PWR): the group is built with -DAGX_PWRPROBE and includes
 * test_mon.c for its fixture, so the real agxpwr_rd / agxpwr_wr32 / agxpwr_udelay and cmd_agxpwr run over fake_mem.c (the step itself is
 * tested in tests/agx_el2_host/test_agxpwr.c). The PMGR island and the GPU window are one host buffer; a read hook plays the PMGR: a
 * PS word's actual field (bits 7:4) follows its target field on the next read. test_mon.c's own tests run first (it is included at the
 * top), so the maps below exist only for these tests. */
#include "test_mon.c"
#include <stdlib.h>

#define GPUWIN 0x2300000000ULL
#define GPUWIN_LEN 0x2610000ULL /* up to past gfx-asc + 0x8114 */
#define DIEWIN 0x2380700000ULL

static u8 *gpuwin, diewin[0x10004];

static u32 *ps_word(u64 pa)
{
    return (u32 *)(gpuwin + (pa - GPUWIN));
}

static void pmgr_follow(u64 addr, u64 len, void *ctx)
{
    static const u64 ps[] = {0x2300e80000ULL, 0x2300e80100ULL, 0x2300e80110ULL};

    for (unsigned i = 0; i < 3; i++)
        if (addr == ps[i]) {
            u32 *w = ps_word(ps[i]);
            *w = (*w & ~0xf0u) | ((*w & 0xfu) << 4);
            (*(int *)ctx)++;
        }
}

static int hook_reads;

static void map_agx(void)
{
    static bool done;

    if (!done) {
        gpuwin = calloc(1, GPUWIN_LEN);
        CHECK(gpuwin != NULL);
        fake_mem_map(GPUWIN, gpuwin, GPUWIN_LEN);
        fake_mem_map(DIEWIN, diewin, sizeof diewin);
        done = true;
    }
    memset(gpuwin + 0xe80000, 0, 0x200);
    *ps_word(0x2300e80000ULL) = 0x000000ff; /* GPX on */
    *ps_word(0x2300e80100ULL) = 0x00000000; /* AFR off */
    *ps_word(0x2300e80110ULL) = 0x0f040300; /* GFX as read on 2026-11-12 */
    *(u32 *)(gpuwin + 0xd04000) = 0x0b030000;
    hook_reads = 0;
    fake_mem_read_hook(pmgr_follow, &hook_reads);
    fake_now_step = 1; /* the 10 us delays must end on a host clock */
}

static void unmap_agx(void)
{
    fake_mem_read_hook(NULL, NULL);
    fake_now_step = 0;
}

TEST(agxpwr_mon_runs_the_step_in_mainloop)
{
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_agx();
    u64 t0 = fake_now;

    CHECK_EQ(mon_exec(&mon, "agxpwr", &o, fake_now), MON_OK);
    text[o.len] = 0;
    CHECK(fake_now - t0 >= 11); /* the one 10 us sgx delay is 10 + 1 ticks at 1000 ticks/ms: agxpwr_udelay really waits */
    unmap_agx();
    CHECK(strncmp(text, "agxpwr: GFX power step:", 23) == 0);
    CHECK(strstr(text, "agxpwr afr 0x2300e80100 write 0x00000000 -> 0x0000000f\n") != NULL);
    CHECK(strstr(text, "agxpwr gfx 0x2300e80110 write 0x0f040300 -> 0x0f04000f\n") != NULL);
    CHECK(strstr(text, "agxpwr chip_info_0 0x2300d04000 = 0x0b030000\n") != NULL);
    CHECK(strstr(text, "agxpwr: done, 22 rows read, domains left on\n") != NULL);
    CHECK_EQ(*ps_word(0x2300e80100ULL), 0x000000ff);
    CHECK_EQ(*ps_word(0x2300e80110ULL), 0x0f0400ff);
    CHECK_EQ(*ps_word(0x2300e80000ULL), 0x000000ff);
    CHECK(hook_reads > 0);
}

/* the read hook records the GPU-window rows (above the PMGR island) in the order they are read, and can latch an SError on one */
static u64 row_seen[64];
static unsigned nrow_seen;
static u64 serror_at;

static void row_spy(u64 addr, u64 len, void *ctx)
{
    pmgr_follow(addr, len, ctx);
    if (addr >= 0x2300d00000ULL && nrow_seen < 64)
        row_seen[nrow_seen++] = addr;
    if (addr == serror_at)
        fake_mem_set_serror(true);
}

static bool row_was_read(u64 addr)
{
    for (unsigned i = 0; i < nrow_seen; i++)
        if (row_seen[i] == addr)
            return true;
    return false;
}

/* a completed load that latched an SError stops the walk (agxpwr_rd rc 2): the later rows are not read */
TEST(agxpwr_mon_serror_during_a_row_stops_the_walk)
{
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_agx();
    nrow_seen = 0;
    serror_at = 0x2302600044ULL;
    fake_mem_read_hook(row_spy, &hook_reads);
    CHECK_EQ(mon_exec(&mon, "agxpwr", &o, fake_now), MON_OK);
    text[o.len] = 0;
    unmap_agx();
    fake_mem_set_serror(false);
    serror_at = 0;
    CHECK(strstr(text, "agxpwr asc_cpu_control 0x2302600044 serror") != NULL);
    CHECK(strstr(text, "agxpwr: stop at row asc_cpu_control, 13 of 22 rows read") != NULL);
    CHECK(row_was_read(0x2302600044ULL));
    CHECK(!row_was_read(0x2302608000ULL));
    CHECK(!row_was_read(0x2302608114ULL));
    CHECK(!row_was_read(0x2302050000ULL));
    CHECK(!row_was_read(0x230000d8c0ULL));
}

/* a faulting guarded load stops the walk (agxpwr_rd rc 1) with the ESR, and no later row is read; the fake fault is sticky, so this
 * test comes after every test that walks the rows */
TEST(agxpwr_mon_row_fault_stops_the_walk)
{
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_agx();
    nrow_seen = 0;
    serror_at = 0;
    fake_mem_fault(0x2300d08000ULL, 4);
    fake_mem_read_hook(row_spy, &hook_reads);
    CHECK_EQ(mon_exec(&mon, "agxpwr", &o, fake_now), MON_OK);
    text[o.len] = 0;
    unmap_agx();
    CHECK(strstr(text, "agxpwr uat_enable 0x2300d08000 fault esr=0x") != NULL);
    CHECK(strstr(text, "agxpwr: stop at row uat_enable, 7 of 22 rows read") != NULL);
    CHECK(row_was_read(0x2300d0401cULL));
    CHECK(!row_was_read(0x2300d08004ULL));
    CHECK(!row_was_read(0x2302600044ULL));
    CHECK(!row_was_read(0x230000d8c0ULL));
}

/* a faulting PS-word store stops the step at the write (agxpwr_wr32 rc 1): the failed word is not waited on, nothing later is
 * written or read; the fake write fault is sticky and so this test runs after the row walks */
TEST(agxpwr_mon_store_fault_stops_the_step)
{
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_agx();
    nrow_seen = 0;
    serror_at = 0;
    fake_mem_write_fault(0x2300e80100ULL, 4);
    fake_mem_read_hook(row_spy, &hook_reads);
    CHECK_EQ(mon_exec(&mon, "agxpwr", &o, fake_now), MON_OK);
    text[o.len] = 0;
    unmap_agx();
    CHECK(strstr(text, "agxpwr afr 0x2300e80100 write fault esr=0x") != NULL);
    CHECK(strstr(text, "agxpwr gfx 0x2300e80110 write") == NULL);
    CHECK(!row_was_read(0x2300d04000ULL));
    CHECK_EQ(*ps_word(0x2300e80100ULL), 0);
    CHECK_EQ(*ps_word(0x2300e80110ULL), 0x0f040300);
}

TEST(agxpwr_mon_refuses_outside_mainloop_and_touches_nothing)
{
    static const u32 stages[] = {DBG_STAGE_BOOT, DBG_STAGE_LAUNCHING, DBG_STAGE_IN_UEFI, DBG_STAGE_PARKED};
    struct dbg_mon_out o = {text, 0, sizeof text};

    for (unsigned i = 0; i < sizeof stages / sizeof stages[0]; i++) {
        start();
        map_agx();
        mbox.main_stage = stages[i];
        o.len = 0;
        CHECK_EQ(mon_exec(&mon, "agxpwr", &o, fake_now), MON_ERR);
        text[o.len] = 0;
        unmap_agx();
        CHECK(strstr(text, "agxpwr: refused: main stage ") != NULL);
        CHECK_EQ(hook_reads, 0);
        CHECK_EQ(*ps_word(0x2300e80100ULL), 0);
        CHECK_EQ(*ps_word(0x2300e80110ULL), 0x0f040300);
    }
}

TEST(agxpwr_mon_takes_no_argument)
{
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_agx();
    CHECK_EQ(mon_exec(&mon, "agxpwr 1", &o, fake_now), MON_ERR);
    text[o.len] = 0;
    unmap_agx();
    CHECK(strstr(text, "bad arguments") != NULL);
    CHECK_EQ(hook_reads, 0);
}

/* the fake's SError flag is sticky, so this test is the last one */
TEST(agxpwr_mon_zz_serror_pending_before_the_step_touches_nothing)
{
    struct dbg_mon_out o = {text, 0, sizeof text};

    start();
    map_agx();
    fake_mem_set_serror(true);
    CHECK_EQ(mon_exec(&mon, "agxpwr", &o, fake_now), MON_ERR);
    text[o.len] = 0;
    unmap_agx();
    fake_mem_set_serror(false);
    CHECK(strstr(text, "agxpwr: serror pending before the step, nothing read or written\n") != NULL);
    CHECK_EQ(hook_reads, 0);
    CHECK_EQ(*ps_word(0x2300e80100ULL), 0);
}
