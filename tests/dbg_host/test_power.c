// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* dbg_power.c: the line of `monitor power` (SMC_TELEM=1 images) from the telemetry page (smc_telem.h) and the guard's status page. The values are chosen
 * for the test, not hardware facts. A value nobody read must never look like a number. */
#include "dbg_test.h"
#include "dbg/dbg_power.h"
#include "cpuperf_guard.h"
#include "fake_mem.h"
#include <stdio.h>
#include <string.h>

#define PAGE 0x30000000ULL
#define GPAGE 0x30010000ULL
#define FPAGE 0x30020000ULL
static struct smct_page P, SCR;
static struct cpuperf_status G, GSCR;
static char B[2048];
static struct floor_lease F;

static void ent(u32 i, u32 ch, u32 stamp)
{
    P.ent[i] = (struct smct_entry){.key = i + 1, .stamp_ms = stamp, .flags = SMCT_EF_VALID | SMCT_EF_SEEN, .ch = (u8)ch};
    P.nent = i + 1;
}

static void set(u32 ch, u32 v)
{
    P.ch[ch] = v;
    P.valid_mask |= 1u << ch;
}

static void fill(void)
{
    memset(&P, 0, sizeof P);
    memset(&G, 0, sizeof G);
    memset(&F, 0, sizeof F);
    P.magic = SMCT_MAGIC;
    P.version = SMCT_VERSION;
    P.seq = 8;
    P.ts_ms = 100000;
    P.flags = SMCT_F_LIVE;
    P.reads_ok = 500;
    set(SMCT_CH_MAINS, 0);
    set(SMCT_CH_CHARGING, 0);
    set(SMCT_CH_BATT_PCT, 42);
    set(SMCT_CH_BATT_MA, (u32)-5321);
    set(SMCT_CH_BATT_MV, 11800);
    set(SMCT_CH_BATTERY, 3047);
    set(SMCT_CH_PSYS, 61250);
    set(SMCT_CH_PDC, 0);
    set(SMCT_CH_GPU, 3582);
    set(SMCT_CH_GPU_HOT, 3655);
    set(SMCT_CH_CPU, 3431);
    set(SMCT_CH_FAN0, 1350);
    set(SMCT_CH_FAN1, 1459);
    ent(0, SMCT_CH_GPU, 99900);
    ent(1, SMCT_CH_GPU, 99400); /* the older one counts */
    ent(2, SMCT_CH_PSYS, 99700);
    ent(3, SMCT_CH_MAINS, 99800);
    ent(4, SMCT_CH_BATT_PCT, 98500);
    ent(5, SMCT_CH_CPU, 99990);
    G.version = CPUPERF_STATUS_VERSION;
    G.guard_mode = GUARD_NORMAL;
    G.t_eff_mc = 84328;
    G.seq = 4;
}

static const char *line(const struct cpuperf_status *g, u64 now)
{
    memset(B, 'x', sizeof B);
    size_t n = dbg_power_format(&P, g, &F, now, B, sizeof B);

    CHECK_EQ(n, strlen(B));
    return B;
}

TEST(a_full_page_gives_one_line_with_units_and_ages)
{
    fill();
    CHECK(!strcmp(line(&G, 100120),
                  "power: page=live age=120ms mains=0 charging=0 batt=42% batt_i=-5321mA batt_v=11800mV batt_t=31.5C psys=61250mW pdc=0mW lid=? batt_full=? gpu=85.0C gpu_hot=92.3C cpu=69.9C "
                  "fan0=1350rpm fan1=1459rpm guard=NORMAL t_eff=84.3C floor=none floor_cleared=0 floor_stray=0 src_age=320ms batt_age=1620ms pwr_age=420ms gpu_age=720ms cpu_age=130ms smc_ok=500 smc_err=0 smc_to=0\n"));
}

TEST(an_invalid_value_is_a_question_mark_and_not_zero)
{
    fill();
    P.valid_mask &= ~(1u << SMCT_CH_GPU | 1u << SMCT_CH_MAINS | 1u << SMCT_CH_BATT_MA);
    line(NULL, 100120);
    CHECK(strstr(B, " mains=? "));
    CHECK(strstr(B, " batt_i=? "));
    CHECK(strstr(B, " gpu=? "));
    CHECK(strstr(B, " gpu_age=? ")); /* the entry says valid, its channel does not */
    CHECK(strstr(B, " guard=? t_eff=? floor=none "));
    CHECK(strstr(B, " batt=42% "));
}

TEST(a_stale_page_shows_no_value_at_all)
{
    fill();
    line(&G, 100000 + SMCT_STALE_MS);
    CHECK(strstr(B, "page=live"));
    line(&G, 100000 + SMCT_STALE_MS + 1);
    CHECK(strstr(B, "page=stale age=3001ms mains=? charging=? batt=? batt_i=? batt_v=? batt_t=? psys=? pdc=? lid=? batt_full=? gpu=? gpu_hot=? cpu=? fan0=? fan1=?"));
    P.ts_ms = 0; /* never published */
    CHECK(strstr(line(&G, 50), "page=stale age=? mains=?"));
}

TEST(a_dead_engine_and_a_blind_guard_say_so)
{
    fill();
    P.flags = SMCT_F_DEAD | SMCT_F_LIVE;
    P.valid_mask = 0;
    G.t_eff_mc = INT32_MAX;
    line(&G, 100100);
    CHECK(strstr(B, "page=dead"));
    CHECK(strstr(B, " t_eff=? "));
    P.flags = SMCT_F_NOENG;
    CHECK(strstr(line(&G, 100100), "page=noengine"));
    P.magic = 0;
    CHECK(!strcmp(line(&G, 100100), "power: no telemetry page\n"));
}

TEST(a_read_that_finished_after_the_clock_sample_is_not_old)
{
    fill();
    P.ent[5].stamp_ms = 100125;
    CHECK(strstr(line(&G, 100120), " cpu_age=0ms "));
}

TEST(the_clock_floor_lease_is_told_in_words)
{
    fill();
    F.state = FL_ST_IDLE;
    CHECK(strstr(line(&G, 100120), " floor=idle floor_cleared=0 "));
    F.state = FL_ST_HELD;
    F.until_ms = 101500;
    CHECK(strstr(line(&G, 100120), " floor=held:1380ms "));
    CHECK(strstr(line(&G, 101600), " floor=held:0ms ")); /* overdue: the next tick clears it */
    F.state = FL_ST_CLEARED;
    F.cleared = 3;
    F.stray = 2;
    F.why = FL_E_EXPIRED;
    CHECK(strstr(line(&G, 100120), " floor=cleared:not-renewed floor_cleared=3 floor_stray=2 "));
    for (u32 w = 0; w < FL_WHY_N; w++) { /* the monitor's words are EL2's */
        char want[64];

        if (w != FL_E_NOTEMP && w != FL_E_HOT && w != FL_E_GUARD && w != FL_E_EXPIRED && w != FL_E_PARK && w != FL_E_UNREG && w != FL_E_STRAY)
            continue;
        F.why = w;
        snprintf(want, sizeof want, " floor=cleared:%s ", fl_why_name(w));
        CHECK(strstr(line(&G, 100120), want));
    }
    CHECK(dbg_power_format(&P, &G, NULL, 100120, B, sizeof B) && strstr(B, " floor=? "));
}

TEST(no_buffer_is_overrun)
{
    fill();
    for (size_t cap = 0; cap < 500; cap++) {
        memset(B, 'x', sizeof B);
        size_t n = dbg_power_format(&P, &G, &F, 100120, B, cap);

        CHECK(B[cap] == 'x');
        CHECK(!cap || (n < cap && B[n] == 0));
    }
}

static u32 HOOKS;
static void racing_writer(u64 addr, u64 len, void *ctx)
{
    (void)ctx;
    if (addr == PAGE && len == sizeof P && HOOKS) {
        HOOKS--;
        P.seq += 2;
    }
}

TEST(the_page_is_copied_under_its_seqlock_and_nothing_is_written)
{
    fill();
    fake_mem_map(PAGE, &P, sizeof P);
    fake_mem_map(GPAGE, &G, sizeof G);
    fake_mem_map(FPAGE, &F, sizeof F);
    F.state = FL_ST_IDLE;
    u64 w = fake_mem_writes;

    dbg_power_show(PAGE, GPAGE, FPAGE, 100120, &SCR, &GSCR, B, sizeof B);
    CHECK(strstr(B, "gpu=85.0C") && strstr(B, "t_eff=84.3C") && strstr(B, " floor=idle "));
    fake_mem_read_hook(racing_writer, NULL);
    HOOKS = 3; /* three torn copies, then a good one */
    dbg_power_show(PAGE, GPAGE, FPAGE, 100120, &SCR, &GSCR, B, sizeof B);
    CHECK(strstr(B, "gpu=85.0C"));
    HOOKS = 1000;
    dbg_power_show(PAGE, GPAGE, FPAGE, 100120, &SCR, &GSCR, B, sizeof B);
    CHECK(!strcmp(B, "power: busy\n"));
    HOOKS = 0;
    P.seq |= 1; /* a write is open */
    dbg_power_show(PAGE, GPAGE, FPAGE, 100120, &SCR, &GSCR, B, sizeof B);
    CHECK(!strcmp(B, "power: busy\n"));
    dbg_power_show(0, GPAGE, FPAGE, 100120, &SCR, &GSCR, B, sizeof B);
    CHECK(!strcmp(B, "power: not resident\n"));
    fake_mem_read_hook(NULL, NULL);
    fake_mem_fault(PAGE, sizeof P);
    dbg_power_show(PAGE, GPAGE, FPAGE, 100120, &SCR, &GSCR, B, sizeof B);
    CHECK(!strcmp(B, "power: unreadable\n"));
    CHECK_EQ(fake_mem_writes, w);
}
