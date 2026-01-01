// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_smctelem.c: the SMC telemetry page and sampler (openboot/src/smc_telem.c, SMC_TELEM=1): page layout, derived channels, the scheduler over the
 * real SMC engine and a scripted fake SMC, freshness at read time, the failure paths. The sampler must never send anything but READ_KEY (0x10),
 * at most two engine actions per poll, and never block. No hardware. */
#include "dbg_test.h"
#include "fake_smc.h"
#include "smc_telem.h"
#include "smc_engine.h"
#include "smc_proto.h"
#include <string.h>

static struct fake_smc FS;
static struct smc_engine ENG;
static struct smct T;
static struct smct_page PG;
static u64 NOW;
static u32 NOPS, NBAD, READS[SMCT_MAX_ENT];
static float VAL[SMCT_MAX_ENT]; /* value of table row i (degC / RPM / W; the SMC's float) */
static u8 FAILING[SMCT_MAX_ENT]; /* 1: answer this row with an error result */
static u32 DELAY_US = 100, SLOW_N;

static int row_of(u32 key)
{
    for (u32 i = 0; i < T.n; i++)
        if (T.key[i] == key)
            return (int)i;
    return -1;
}

static void responder(struct fake_smc *f, u64 msg, void *ctx)
{
    (void)ctx;
    u64 id = (msg >> 12) & 0xf;
    u32 op = (u32)(msg & 0xff), key = (u32)(msg >> 32);
    int r = row_of(key);
    u32 bits = 0;

    NOPS++;
    if (op != 0x10 || r < 0) {
        NBAD++; /* nothing but READ_KEY of a table key ever reaches the SMC */
        fake_smc_inject(f, f->now + DELAY_US, id << 12 | 0x84);
        return;
    }
    READS[r]++;
    if (FAILING[r]) {
        fake_smc_inject(f, f->now + DELAY_US, id << 12 | 0x84);
        return;
    }
    memcpy(&bits, &VAL[r], 4);
    fake_smc_inject(f, f->now + (SLOW_N ? (SLOW_N--, 50000u) : DELAY_US), id << 12 | 4ull << 16 | (u64)bits << 32);
}

static void rig(const char *gpu_key)
{
    memset(&FS, 0, sizeof FS);
    memset(READS, 0, sizeof READS);
    memset(FAILING, 0, sizeof FAILING);
    NOPS = NBAD = 0;
    NOW = 1000;
    DELAY_US = 100;
    SLOW_N = 0;
    fake_smc_init(&FS, 0);
    fake_smc_set_time(&FS, NOW * 1000);
    FS.on_send = responder;
    smc_eng_init(&ENG, fake_smc_xport(&FS), 0, 1);
    smct_init(&T, &PG, gpu_key);
    for (u32 i = 0; i < T.n; i++)
        VAL[i] = 1.0f;
}

static void setv(const char *name, float v)
{
    int r = row_of(smc_fourcc(name));

    CHECK(r >= 0);
    VAL[r] = v;
}

static void run_ms(u32 ms)
{
    for (u32 i = 0; i < ms; i++) {
        NOW++;
        fake_smc_set_time(&FS, NOW * 1000);
        smc_eng_pump(&ENG);
        smct_poll(&T, &ENG, NOW, true);
        FS.nlog = 0; /* the fake's send log is only 512 words */
    }
}

static u32 chan(u32 ch)
{
    u64 v = 0;

    CHECK(smct_win_read(&T, NOW, SMCT_CH_OFF + 4 * ch, 4, &v));
    return (u32)v;
}

static u32 mask(void)
{
    u64 v = 0;

    CHECK(smct_win_read(&T, NOW, SMCT_VALID_OFF, 4, &v));
    return (u32)v;
}

TEST(layout_header_and_table_are_well_formed)
{
    u64 v = 0;

    rig(NULL);
    CHECK_EQ(sizeof(struct smct_page), 0x1000);
    CHECK_EQ(PG.magic, 0x4D54424Fu);
    CHECK_MEM(&PG.magic, "OBTM", 4);
    CHECK_EQ(PG.version, SMCT_VERSION);
    CHECK_EQ(PG.ent_off, 0x100);
    CHECK_EQ(PG.ent_size, 16);
    CHECK_EQ(PG.nent, smct_nkeys);
    CHECK(smct_nkeys > 20 && smct_nkeys <= SMCT_MAX_ENT);
    for (u32 i = 0; i < smct_nkeys; i++) { /* four printable characters, unique, every key a distinct row */
        CHECK_EQ(strlen(smct_keys[i].name), 4);
        CHECK(smct_keys[i].period_ms >= 250 && smct_keys[i].fresh_ms > smct_keys[i].period_ms);
        for (u32 j = i + 1; j < smct_nkeys; j++)
            CHECK(strcmp(smct_keys[i].name, smct_keys[j].name) != 0);
    }
    CHECK(smct_win_read(&T, 0, 0, 8, &v)); /* magic and version in one 8-byte load */
    CHECK_EQ(v, (u64)SMCT_MAGIC | (u64)SMCT_VERSION << 32);
    CHECK_EQ(mask(), 0); /* nothing sampled yet: every channel invalid */
}

TEST(units_and_plausibility)
{
    u32 v = 0;

    CHECK_EQ(smct_milli_c_to_dk(0), 2732);
    CHECK_EQ(smct_milli_c_to_dk(45500), 3187);
    CHECK_EQ(smct_milli_c_to_dk(-40001), 0);
    CHECK_EQ(smct_milli_c_to_dk(150001), 0);
    CHECK(smct_channel_value(SMCT_CH_GPU, 45500, &v) && v == 3187);
    CHECK(!smct_channel_value(SMCT_CH_GPU, 200000, &v));
    CHECK(smct_channel_value(SMCT_CH_FAN0, 1459000, &v) && v == 1459);
    CHECK(smct_channel_value(SMCT_CH_FAN0, 0, &v) && v == 0); /* a stopped fan is a value */
    CHECK(!smct_channel_value(SMCT_CH_FAN0, -1, &v));
    CHECK(smct_channel_value(SMCT_CH_PSYS, 6863, &v) && v == 6863);
    CHECK(!smct_channel_value(SMCT_CH_PSYS, -5, &v));
    CHECK(!smct_channel_value(SMCT_CH_COUNT, 1, &v));
}

TEST(sampler_fills_channels_reads_only_and_stays_bounded)
{
    rig(NULL);
    setv("Tg08", 44.0f);
    setv("Tg0j", 46.5f); /* the GPU channel is the max of its sensors */
    setv("TCMb", 52.0f);
    setv("Tp00", 61.25f);
    setv("F0Ac", 1459.0f);
    setv("F1Ac", 1458.0f);
    setv("F0Mx", 5349.0f);
    setv("PSTR", 6.875f); /* W (exactly representable) */
    setv("Ts0P", 29.0f);
    run_ms(3500);
    CHECK_EQ(NBAD, 0u);
    CHECK(T.acts_max <= 2u); /* one completion and one submit at most, per poll */
    CHECK_EQ(chan(SMCT_CH_GPU), 3197);                 /* 46.5 C */
    CHECK_EQ(chan(SMCT_CH_CPU), 3344);                 /* 61.25 C = max(TCMb 52, Tp00 61.25, others 1.0) */
    CHECK_EQ(chan(SMCT_CH_FAN0), 1459);
    CHECK_EQ(chan(SMCT_CH_FAN1), 1458);
    CHECK_EQ(chan(SMCT_CH_FAN0_MAX), 5349);
    CHECK_EQ(chan(SMCT_CH_PSYS), 6875);
    CHECK_EQ(chan(SMCT_CH_SKIN), 3022);
    CHECK((mask() >> SMCT_CH_GPU) & 1u);
    CHECK_EQ(chan(SMCT_CH_PGPU), 0); /* the build named no GPU power key: never valid */
    CHECK(!((mask() >> SMCT_CH_PGPU) & 1u));
    CHECK(PG.flags & SMCT_F_LIVE);
    CHECK_EQ(PG.seq & 1u, 0u); /* stable between publishes */
    CHECK(PG.seq >= 2u);
    for (u32 i = 0; i < PG.nent; i++) /* every row was read at least once within the 3.5 s (the slowest period is 10 s: only the first pass) */
        CHECK(READS[i] >= 1u);
}

TEST(periods_are_kept_and_the_slow_rows_do_not_starve_the_fast_ones)
{
    int g = 0, p = 0;

    rig(NULL);
    run_ms(10000);
    g = row_of(smc_fourcc("Tg08"));
    p = row_of(smc_fourcc("P3F2"));
    CHECK(g >= 0 && p >= 0);
    CHECK(READS[g] >= 36 && READS[g] <= 41);  /* 250 ms period over 10 s */
    CHECK(READS[p] >= 4 && READS[p] <= 6);    /* 2000 ms period */
    CHECK_EQ(NBAD, 0u);
    CHECK(PG.reads_err == 0 && PG.timeouts == 0);
}

TEST(a_stale_page_reads_every_channel_invalid_at_read_time)
{
    u64 v = 1;

    rig(NULL);
    setv("Tg08", 50.0f);
    run_ms(2000);
    CHECK_EQ(chan(SMCT_CH_GPU), 3232);
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS, SMCT_CH_OFF + 4 * SMCT_CH_GPU, 4, &v) && v == 3232); /* exactly at the limit: still served */
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS + 1, SMCT_CH_OFF + 4 * SMCT_CH_GPU, 4, &v));
    CHECK_EQ(v, 0);
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS + 1, SMCT_VALID_OFF, 4, &v));
    CHECK_EQ(v, 0);
    CHECK(smct_win_read(&T, NOW + 100000, 0x10, 8, &v)); /* the header stays readable: a guest can see how old the page is */
    CHECK_EQ(v, PG.ts_ms);
    CHECK(smct_win_read(&T, NOW + 100000, SMCT_ENT_OFF, 4, &v)); /* and the raw entries */
    CHECK_EQ(v, PG.ent[0].key);
}

TEST(entries_age_out_of_their_channel_when_the_reads_stop)
{
    rig(NULL);
    setv("Tg08", 50.0f);
    run_ms(1500);
    CHECK((mask() >> SMCT_CH_GPU) & 1u);
    for (u32 i = 0; i < T.n; i++)
        FAILING[i] = 1; /* every key now fails: the values age out (fresh 1500 ms for the fast rows), the heartbeat keeps the page young */
    run_ms(4000);
    CHECK(!((mask() >> SMCT_CH_GPU) & 1u));
    CHECK_EQ(chan(SMCT_CH_GPU), 0);
    CHECK(PG.reads_err > 10u);
    CHECK_EQ(NBAD, 0u);
}

TEST(a_failing_or_implausible_key_does_not_poison_its_channel)
{
    int a = 0, b = 0;

    rig(NULL);
    a = row_of(smc_fourcc("Tg08"));
    b = row_of(smc_fourcc("Tg0a"));
    setv("Tg08", 400.0f); /* implausible: rejected, flagged */
    setv("Tg0a", 47.0f);
    FAILING[row_of(smc_fourcc("Tg0d"))] = 1;
    run_ms(3000);
    CHECK(PG.ent[a].flags & SMCT_EF_RANGE);
    CHECK(!(PG.ent[a].flags & SMCT_EF_VALID));
    CHECK(PG.ent[b].flags & SMCT_EF_VALID);
    CHECK(PG.ent[row_of(smc_fourcc("Tg0d"))].errs >= 3);
    CHECK_EQ(chan(SMCT_CH_GPU), 3202); /* 47 C: Tg0a; the others read 1.0 C or are rejected */
}

TEST(no_engine_or_a_dead_engine_publishes_invalid_channels_and_sends_nothing)
{
    u64 v = 0;

    rig(NULL);
    setv("Tg08", 50.0f);
    run_ms(1500);
    CHECK((mask() >> SMCT_CH_GPU) & 1u);
    FS.crash = true; /* the transport crashes: the engine goes dead at the next pump */
    run_ms(10);
    CHECK(ENG.dead);
    CHECK(PG.flags & SMCT_F_DEAD);
    CHECK_EQ(mask(), 0);
    CHECK_EQ(chan(SMCT_CH_GPU), 0);
    u32 ops = NOPS;
    run_ms(1000);
    CHECK_EQ(NOPS, ops); /* no traffic on a dead engine */
    CHECK(smct_win_read(&T, NOW, 0x1c, 4, &v)); /* the page stays fresh (heartbeat) so the guest can see DEAD, not just silence */
    CHECK(PG.ts_ms + 1000 > NOW);

    rig(NULL);
    smct_poll(&T, NULL, NOW, true);
    CHECK(PG.flags & SMCT_F_NOENG);
    CHECK_EQ(mask(), 0);
    CHECK_EQ(NOPS, 0u);
}

TEST(a_busy_host_gets_no_submit_and_a_full_mailbox_changes_nothing)
{
    rig(NULL);
    for (u32 i = 0; i < 100; i++) {
        NOW++;
        fake_smc_set_time(&FS, NOW * 1000);
        smc_eng_pump(&ENG);
        smct_poll(&T, &ENG, NOW, false); /* the host has another request in flight */
    }
    CHECK_EQ(NOPS, 0u);
    CHECK_EQ(T.id, -1);
    FS.full = true;
    run_ms(50);
    CHECK_EQ(NOPS, 0u);
    CHECK(PG.busy > 0u);
    CHECK_EQ(PG.reads_err, 0u); /* a full mailbox is not a read error */
    FS.full = false;
    run_ms(2000);
    CHECK(PG.reads_ok > 10u);
}

TEST(a_reply_that_never_comes_times_out_and_the_next_key_goes_on)
{
    rig(NULL);
    SLOW_N = 2; /* two replies 50 ms late: beyond the engine's 20 ms timeout (three in a row would kill the engine for everybody, see the next test) */
    run_ms(500);
    CHECK_EQ(PG.timeouts, 2u);
    CHECK(!ENG.dead);
    CHECK_EQ(NBAD, 0u);
    run_ms(3000);
    CHECK(PG.reads_ok > 20u);
}

TEST(the_gpu_power_key_of_the_build_feeds_its_channel)
{
    u32 n0;

    rig("PP1b"); /* a key of the walk: the row is retagged, not duplicated */
    n0 = smct_nkeys;
    CHECK_EQ(T.n, n0);
    setv("PP1b", 12.5f);
    run_ms(2000);
    CHECK((mask() >> SMCT_CH_PGPU) & 1u);
    CHECK_EQ(chan(SMCT_CH_PGPU), 12500);

    rig("PZZZ"); /* a key the table does not know: one more row, the sampler asks the SMC for it */
    CHECK_EQ(T.n, n0 + 1);
    setv("PZZZ", 3.0f);
    run_ms(2000);
    CHECK_EQ(chan(SMCT_CH_PGPU), 3000);
}

TEST(window_reads_follow_the_cppc_access_rules)
{
    u64 v = 0;

    rig(NULL);
    run_ms(1000);
    CHECK(!smct_win_read(&T, NOW, 0x40, 2, &v));          /* 2-byte */
    CHECK(!smct_win_read(&T, NOW, 0x41, 4, &v));          /* misaligned */
    CHECK(!smct_win_read(&T, NOW, 0x44, 8, &v));          /* 8-byte at a 4-byte offset */
    CHECK(!smct_win_read(&T, NOW, 0x1000, 4, &v));        /* past the end */
    CHECK(!smct_win_read(&T, NOW, 0xffc, 8, &v));         /* straddles the end */
    CHECK(smct_win_read(&T, NOW, 0xff8, 8, &v) && v == 0); /* the tail is zero */
    CHECK(smct_win_read(&T, NOW, SMCT_CH_OFF + 4 * SMCT_CH_COUNT, 4, &v) && v == 0); /* unused channel slots read 0 */
    CHECK(smct_win_read(&T, NOW, 0x20, 8, &v));           /* nent | ent_off<<32 */
    CHECK_EQ(v, (u64)smct_nkeys | (u64)SMCT_ENT_OFF << 32);
    {
        struct smct_entry *e = &PG.ent[row_of(smc_fourcc("F0Ac"))];
        u64 lo = 0, hi = 0;
        u32 off = SMCT_ENT_OFF + (u32)(e - PG.ent) * SMCT_ENT_SIZE;

        CHECK(smct_win_read(&T, NOW, off, 8, &lo) && smct_win_read(&T, NOW, off + 8, 8, &hi));
        CHECK_EQ((u32)lo, e->key);
        CHECK_EQ((u32)(lo >> 32), (u32)e->milli);
        CHECK_EQ((u32)hi, e->stamp_ms);
        CHECK_EQ((u16)(hi >> 32), e->flags);
        CHECK_EQ((u8)(hi >> 48), SMCT_CH_FAN0);
    }
}

TEST(the_seqlock_is_odd_only_inside_a_publish)
{
    u32 last = 0;

    rig(NULL);
    for (u32 i = 0; i < 3000; i++) {
        NOW++;
        fake_smc_set_time(&FS, NOW * 1000);
        smc_eng_pump(&ENG);
        smct_poll(&T, &ENG, NOW, true);
        FS.nlog = 0;
        CHECK_EQ(PG.seq & 1u, 0u); /* a poll returns with the page stable */
        CHECK(PG.seq >= last);
        last = PG.seq;
    }
    CHECK(last > 100u);
}

TEST(three_late_replies_in_a_row_are_the_engines_dead_rule_and_the_page_says_so)
{
    rig(NULL);
    SLOW_N = 100;
    run_ms(500);
    CHECK(ENG.dead); /* smc_engine.h: three consecutive timeouts, sticky until reboot, for the guard and the fans too */
    CHECK(PG.flags & SMCT_F_DEAD);
    CHECK_EQ(mask(), 0);
}
