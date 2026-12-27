// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_smctelem.c: the SMC telemetry page and sampler (openboot/src/smc_telem.c, SMC_TELEM=1): page layout, derived channels, the scheduler over the
 * real SMC engine and a scripted fake SMC, freshness at read time, the failure paths. The sampler must never send anything but READ_KEY (0x10),
 * at most two engine actions per poll, and never block. No hardware. */
#include "dbg_test.h"
#include "fake_smc.h"
#include "fanctl.h"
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
static int SHORT_ROW = -1;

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
    u32 len = T.type[r] == SMCT_T_FLT ? 4 : T.type[r] == SMCT_T_U8 ? 1 : 2;

    if (((msg >> 16) & 0xff) != len)
        NBAD++; /* the request names the key's own length */
    if (T.type[r] == SMCT_T_FLT)
        memcpy(&bits, &VAL[r], 4);
    else
        bits = (u32)(s32)VAL[r] & (len == 1 ? 0xffu : 0xffffu);
    if (SHORT_ROW == r)
        len++; /* a reply of another length than the key's */
    fake_smc_inject(f, f->now + (SLOW_N ? (SLOW_N--, 50000u) : DELAY_US), id << 12 | (u64)len << 16 | (u64)bits << 32);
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
    SHORT_ROW = -1;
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
        CHECK(smct_keys[i].period_ms >= 200 && smct_keys[i].fresh_ms > smct_keys[i].period_ms); /* 200: the lid and the mains, five times a second */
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

static bool valid(u32 ch)
{
    return (mask() >> ch) & 1u;
}

TEST(the_power_source_channels_follow_their_keys)
{
    rig(NULL);
    setv("CHCE", 1);
    setv("CHSC", 1);
    setv("B0AC", 4761);
    setv("B0AV", 12681);
    setv("B0UC", 79);
    setv("B0CM", 100);
    setv("PDTR", 139.75f);
    setv("TB0T", 26.5f);
    run_ms(3000);
    CHECK_EQ(NBAD, 0u);
    CHECK_EQ(chan(SMCT_CH_MAINS), 1);
    CHECK_EQ(chan(SMCT_CH_CHARGING), 1);
    CHECK_EQ((s32)chan(SMCT_CH_BATT_MA), 4761);
    CHECK_EQ(chan(SMCT_CH_BATT_MV), 12681);
    CHECK_EQ(chan(SMCT_CH_BATT_PCT), 79);
    CHECK_EQ(chan(SMCT_CH_PDC), 139750);
    /* the cable is pulled: 0 is a valid answer, the current turns negative */
    setv("CHCE", 0);
    setv("CHSC", 0);
    setv("B0AC", -5321);
    setv("PDTR", 0);
    run_ms(1500);
    CHECK(valid(SMCT_CH_MAINS) && chan(SMCT_CH_MAINS) == 0);
    CHECK(valid(SMCT_CH_CHARGING) && chan(SMCT_CH_CHARGING) == 0);
    CHECK(valid(SMCT_CH_BATT_MA));
    CHECK_EQ((s32)chan(SMCT_CH_BATT_MA), -5321);
    CHECK(valid(SMCT_CH_PDC) && chan(SMCT_CH_PDC) == 0);
}

TEST(the_battery_percentage_needs_a_full_value_and_never_exceeds_100)
{
    rig(NULL);
    setv("B0UC", 40);
    setv("B0CM", 80);
    run_ms(3000);
    CHECK_EQ(chan(SMCT_CH_BATT_PCT), 50);
    rig(NULL);
    setv("B0UC", 40);
    setv("B0CM", 0); /* no division by it */
    run_ms(3000);
    CHECK(!valid(SMCT_CH_BATT_PCT));
    rig(NULL);
    setv("B0UC", 101);
    setv("B0CM", 100);
    run_ms(3000);
    CHECK(!valid(SMCT_CH_BATT_PCT));
    rig(NULL);
    setv("B0UC", 40);
    FAILING[row_of(smc_fourcc("B0CM"))] = 1;
    run_ms(3000);
    CHECK(!valid(SMCT_CH_BATT_PCT));
}

TEST(a_reply_of_the_wrong_length_is_no_value)
{
    rig(NULL);
    setv("CHCE", 1);
    SHORT_ROW = row_of(smc_fourcc("CHCE"));
    run_ms(3000);
    CHECK(!valid(SMCT_CH_MAINS));
    CHECK(PG.reads_err > 0);
}

TEST(the_power_source_ages_out_like_every_channel)
{
    rig(NULL);
    setv("CHCE", 1);
    run_ms(1000);
    CHECK(valid(SMCT_CH_MAINS));
    for (u32 i = 0; i < T.n; i++)
        FAILING[i] = 1;
    run_ms(4000);
    CHECK(!valid(SMCT_CH_MAINS)); /* no reading, not "no mains" */
    CHECK_EQ(chan(SMCT_CH_MAINS), 0);
}

TEST(the_gpu_channel_has_the_hottest_sensors_and_the_estimate_stays_apart)
{
    rig(NULL);
    setv("Tg08", 90.0f);
    setv("Tg3B", 95.25f);
    setv("TVDG", 102.0f);
    run_ms(1000);
    CHECK_EQ(chan(SMCT_CH_GPU), 3684);
    CHECK_EQ(chan(SMCT_CH_GPU_HOT), 3752);
}

/* the reading behind the clock-floor lease: strict */
TEST(the_safety_reading_needs_every_gpu_key_fresh)
{
    s32 mc = 0;

    rig(NULL);
    CHECK(!smct_gpu_hottest(NULL, NOW, 2000, &mc));
    CHECK(!smct_gpu_hottest(&T, NOW, 2000, &mc)); /* nothing read yet */
    setv("Tg08", 70.0f);
    setv("Tg3B", 74.5f);
    setv("TVDG", 81.25f);
    run_ms(1500);
    CHECK(smct_gpu_hottest(&T, NOW, 2000, &mc) && mc == 81250);
    setv("TVDG", 60.0f); /* whichever is hotter */
    run_ms(1000);
    CHECK(smct_gpu_hottest(&T, NOW, 2000, &mc) && mc == 74500);
    u64 stamp = PG.ent[row_of(smc_fourcc("Tg0d"))].stamp_ms;
    CHECK(!smct_gpu_hottest(&T, stamp + 2300, 2000, &mc)); /* older than 2 s, though the page itself still serves it */
    FAILING[row_of(smc_fourcc("Tg0d"))] = 1; /* one of ten stops answering: no reading, it could be the hot one */
    run_ms(600);
    CHECK(!smct_gpu_hottest(&T, NOW, 2000, &mc));
    CHECK(chan(SMCT_CH_GPU) != 0);
    FAILING[row_of(smc_fourcc("Tg0d"))] = 0;
    run_ms(600);
    CHECK(smct_gpu_hottest(&T, NOW, 2000, &mc));
    setv("TVDG", 400.0f); /* implausible */
    run_ms(600);
    CHECK(!smct_gpu_hottest(&T, NOW, 2000, &mc));
    setv("TVDG", 61.0f);
    run_ms(600);
    CHECK(smct_gpu_hottest(&T, NOW, 2000, &mc));
    FS.crash = true;
    run_ms(10);
    CHECK(!smct_gpu_hottest(&T, NOW, 2000, &mc));
    rig(NULL); /* a chip without the estimate, or without the sensors: no reading at all */
    FAILING[row_of(smc_fourcc("TVDG"))] = 1;
    run_ms(1500);
    CHECK(!smct_gpu_hottest(&T, NOW, 2000, &mc));
}

/* CPUPERF_FANS_GPU: what the fan controller gets instead of the guard's t_eff */
TEST(the_fan_input_is_the_hotter_of_cpu_and_gpu_and_is_never_lowered)
{
    rig(NULL);
    CHECK_EQ(smct_fan_temp(NULL, NOW, 60000), 60000);
    CHECK_EQ(smct_fan_temp(&T, NOW, 60000), 60000); /* nothing read yet */
    setv("Tg08", 70.0f);
    setv("Tg3B", 95.25f);
    setv("TVDG", 102.0f); /* the estimate does not count */
    run_ms(1000);
    CHECK_EQ(smct_fan_temp(&T, NOW, 60000), 95250);
    CHECK_EQ(smct_fan_temp(&T, NOW, 97000), 97000);
    CHECK_EQ(smct_fan_temp(&T, NOW, INT32_MAX), INT32_MAX); /* a blind guard stays blind */
    setv("Tg3B", 400.0f); /* implausible: the next hottest counts */
    run_ms(1000);
    CHECK_EQ(smct_fan_temp(&T, NOW, 60000), 70000);
    CHECK_EQ(smct_fan_temp(&T, NOW + 5000, 60000), 60000); /* old values do not count */
    FS.crash = true;
    run_ms(10);
    CHECK_EQ(smct_fan_temp(&T, NOW, 60000), 60000); /* nor does a dead engine's page */
}

TEST(a_hot_gpu_engages_the_early_fan_override_with_a_cool_cpu)
{
    struct fan_early e = {0};

    rig(NULL);
    setv("Tg3B", 87.0f);
    run_ms(1000);
    CHECK(!fan_early_step(&e, NOW, smct_fan_temp(&T, NOW, 60000)));
    setv("Tg3B", 88.5f);
    run_ms(1000);
    CHECK(!fan_early_step(&e, NOW, 60000)); /* today's input */
    CHECK(fan_early_step(&e, NOW, smct_fan_temp(&T, NOW, 60000)));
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

/* ---- the battery as the guest's ACPI reads it (BAT0 / AC0): what each state leaves in the page ---- */

#define BATT_BITS ((1u << SMCT_CH_MAINS) | (1u << SMCT_CH_CHARGING) | (1u << SMCT_CH_BATT_PCT) | (1u << SMCT_CH_BATT_MA) | (1u << SMCT_CH_BATT_MV) | \
                   (1u << SMCT_CH_BATT_FULL) | (1u << SMCT_CH_BATT_DESIGN) | (1u << SMCT_CH_BATT_CYCLES) | (1u << SMCT_CH_LID))

static void batt_rig(void)
{
    rig(NULL);
    smct_add_battery_capacity(&T);
    setv("CHCE", 1);
    setv("CHSC", 0);
    setv("B0AC", 0);
    setv("B0AV", 12895);
    setv("B0UC", 88);
    setv("B0CM", 100);
    setv("B0FC", 8579);
    setv("B0DC", 8693);
    setv("B0CT", 17);
}

TEST(the_capacity_rows_exist_only_when_added_and_are_slow)
{
    u64 v = 0;

    rig(NULL);
    CHECK_EQ(T.n, smct_nkeys);
    CHECK_EQ(row_of(smc_fourcc("B0FC")), -1);
    CHECK_EQ(row_of(smc_fourcc("B0RM")), -1);
    run_ms(3000);
    CHECK(!valid(SMCT_CH_BATT_FULL) && !valid(SMCT_CH_BATT_DESIGN) && !valid(SMCT_CH_BATT_CYCLES));

    batt_rig();
    CHECK_EQ(T.n, smct_nkeys + 3);
    CHECK_EQ(PG.nent, smct_nkeys + 3);
    CHECK_EQ(row_of(smc_fourcc("B0RM")), -1);
    run_ms(3000);
    CHECK_EQ(NBAD, 0u);
    CHECK_EQ(mask() & BATT_BITS, BATT_BITS);
    CHECK_EQ(chan(SMCT_CH_BATT_FULL), 8579);
    CHECK_EQ(chan(SMCT_CH_BATT_DESIGN), 8693);
    CHECK_EQ(chan(SMCT_CH_BATT_CYCLES), 17);
    CHECK_EQ(chan(SMCT_CH_BATT_PCT), 88);
    CHECK(smct_win_read(&T, NOW, 0x94, 4, &v) && v == 8579); /* the offsets the AML has */
    CHECK(smct_win_read(&T, NOW, 0x98, 4, &v) && v == 8693);
    CHECK(smct_win_read(&T, NOW, 0x9c, 4, &v) && v == 17);
    run_ms(120000);
    CHECK(READS[row_of(smc_fourcc("B0FC"))] >= 2 && READS[row_of(smc_fourcc("B0FC"))] <= 3); /* every 60 s */
    CHECK(valid(SMCT_CH_BATT_FULL));
}

TEST(battery_charging_discharging_and_a_negative_current)
{
    batt_rig();
    setv("CHSC", 1);
    setv("B0AC", 4761);
    run_ms(3000);
    CHECK_EQ(chan(SMCT_CH_MAINS), 1);
    CHECK_EQ(chan(SMCT_CH_CHARGING), 1);
    CHECK_EQ((s32)chan(SMCT_CH_BATT_MA), 4761);
    setv("CHCE", 0);
    setv("CHSC", 0);
    setv("B0AC", -5321);
    run_ms(1500);
    CHECK(valid(SMCT_CH_MAINS) && chan(SMCT_CH_MAINS) == 0);
    CHECK(valid(SMCT_CH_BATT_MA));
    CHECK_EQ((s32)chan(SMCT_CH_BATT_MA), -5321);
}

TEST(a_stale_page_leaves_no_battery_value_valid)
{
    u64 v = 1;

    batt_rig();
    run_ms(3000);
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS + 1, SMCT_VALID_OFF, 4, &v) && v == 0);
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS + 1, 0, 4, &v) && v == SMCT_MAGIC); /* the page is still there: a battery with unknown values */
}

TEST(each_failing_battery_key_clears_only_its_own_bit)
{
    static const struct { const char *key; u32 ch; } k[] = {
        {"CHCE", SMCT_CH_MAINS}, {"CHSC", SMCT_CH_CHARGING}, {"B0UC", SMCT_CH_BATT_PCT}, {"B0AC", SMCT_CH_BATT_MA}, {"B0AV", SMCT_CH_BATT_MV},
        {"B0FC", SMCT_CH_BATT_FULL}, {"B0DC", SMCT_CH_BATT_DESIGN}, {"B0CT", SMCT_CH_BATT_CYCLES}, {"MSLD", SMCT_CH_LID},
    };

    for (u32 i = 0; i < sizeof k / sizeof k[0]; i++) {
        batt_rig();
        FAILING[row_of(smc_fourcc(k[i].key))] = 1;
        run_ms(3000);
        CHECK_EQ(mask() & BATT_BITS, BATT_BITS & ~(1u << k[i].ch));
        CHECK_EQ(chan(k[i].ch), 0);
    }
}

TEST(an_empty_capacity_is_no_reading_and_zero_cycles_is)
{
    batt_rig();
    setv("B0FC", 0);
    setv("B0DC", 0);
    setv("B0CT", 0);
    run_ms(3000);
    CHECK(!valid(SMCT_CH_BATT_FULL) && !valid(SMCT_CH_BATT_DESIGN));
    CHECK(valid(SMCT_CH_BATT_CYCLES) && chan(SMCT_CH_BATT_CYCLES) == 0);
}

/* ---- the lid ---- */

TEST(the_lid_byte_is_published_raw_in_its_own_field)
{
    u64 v = 0;

    rig(NULL);
    CHECK(PG.flags & SMCT_F_LID); /* the field exists before any read: the AML tells an older EL2 by this bit */
    CHECK_EQ(SMCT_CH_OFF + 4 * SMCT_CH_LID, 0xa0);
    CHECK_EQ(1u << SMCT_CH_LID, 0x01000000u);
    CHECK_EQ(SMCT_F_LID, 8u);
    /* the offsets and bits the battery AML has */
    CHECK_EQ(SMCT_CH_OFF + 4 * SMCT_CH_MAINS, 0x7c);
    CHECK_EQ(SMCT_CH_OFF + 4 * SMCT_CH_BATT_MV, 0x8c);
    CHECK_EQ(SMCT_CH_MAINS, 15);
    CHECK_EQ(SMCT_CH_BATT_FULL, 21);
    setv("MSLD", 0);
    run_ms(1500);
    CHECK(valid(SMCT_CH_LID) && chan(SMCT_CH_LID) == 0);
    setv("MSLD", 1);
    run_ms(1000);
    CHECK(smct_win_read(&T, NOW, 0xa0, 4, &v) && v == 1);
    setv("MSLD", 0x7f); /* not interpreted here */
    run_ms(1000);
    CHECK_EQ(chan(SMCT_CH_LID), 0x7f);
    CHECK_EQ(NBAD, 0u);
}

TEST(the_lid_and_the_mains_are_read_five_times_a_second)
{
    rig(NULL);
    run_ms(10000);
    CHECK(READS[row_of(smc_fourcc("MSLD"))] >= 46 && READS[row_of(smc_fourcc("MSLD"))] <= 51); /* 200 ms */
    CHECK(READS[row_of(smc_fourcc("CHCE"))] >= 46 && READS[row_of(smc_fourcc("CHCE"))] <= 51);
}

TEST(a_stale_page_has_no_lid_value_but_still_says_it_has_the_field)
{
    u64 v = 1;

    rig(NULL);
    setv("MSLD", 1);
    run_ms(1500);
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS + 1, 0xa0, 4, &v) && v == 0);
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS + 1, SMCT_VALID_OFF, 4, &v) && v == 0);
    CHECK(smct_win_read(&T, PG.ts_ms + SMCT_STALE_MS + 1, 0x18, 4, &v) && (v & SMCT_F_LID));
}

/* ---- the change signal (SMCT_EV_INTID) ---- */

/* run the sampler and a 1 ms tick; returns the signals raised */
static u32 ticks(u32 ms)
{
    u32 n = 0;

    for (u32 i = 0; i < ms; i++) {
        run_ms(1);
        n += smct_event_due(&T, NOW);
    }
    return n;
}

/* a settled page the guest has read, past the make-up signal */
static void ev_rig(void)
{
    batt_rig();
    setv("MSLD", 0);
    run_ms(3000);
    smct_guest_read(&T);
    CHECK_EQ(ticks(SMCT_EV_MAKEUP_MS + 100), 1u);
}

TEST(nothing_is_signalled_before_the_guest_reads_and_then_one_makeup_signal)
{
    batt_rig();
    setv("MSLD", 0);
    CHECK_EQ(ticks(3000), 0u);
    setv("MSLD", 1);
    CHECK_EQ(ticks(20000), 0u); /* no reader, no interrupt */
    smct_guest_read(&T);
    CHECK_EQ(ticks(SMCT_EV_MAKEUP_MS - 10), 0u);
    CHECK_EQ(ticks(20), 1u);
    CHECK_EQ(ticks(30000), 0u); /* once */
}

TEST(each_change_is_one_signal_and_no_change_is_none)
{
    static const struct { const char *key; float a, b; } k[] = {{"MSLD", 1, 0}, {"CHCE", 0, 1}, {"CHSC", 1, 0}, {"B0UC", 87, 88}};

    ev_rig();
    CHECK(PG.flags & SMCT_F_EVT);
    CHECK_EQ(SMCT_F_EVT, 0x10u);
    CHECK_EQ(SMCT_EV_INTID, 149u);
    CHECK_EQ(ticks(20000), 0u);
    for (u32 i = 0; i < sizeof k / sizeof k[0]; i++) {
        setv(k[i].key, k[i].a);
        CHECK_EQ(ticks(3000), 1u);
        setv(k[i].key, k[i].b);
        CHECK_EQ(ticks(3000), 1u);
    }
    setv("B0AC", -900); /* current and voltage change all the time: no signal */
    setv("B0AV", 12000);
    CHECK_EQ(ticks(5000), 0u);
}

TEST(a_lid_change_is_signalled_within_a_quarter_second)
{
    u32 ms = 0;

    ev_rig();
    setv("MSLD", 1);
    while (ms < 1000 && !ticks(1))
        ms++;
    CHECK(ms <= 250);
}

TEST(a_flapping_lid_is_at_most_five_signals_a_second_and_the_last_state_arrives)
{
    u32 n = 0, last = 0;

    ev_rig();
    for (u32 i = 0; i < 10000; i++) {
        if (i % 37 == 0)
            setv("MSLD", (float)((i / 37) & 1u));
        if (ticks(1)) {
            CHECK(!n || NOW - last >= SMCT_EV_MIN_MS);
            last = (u32)NOW;
            n++;
        }
    }
    CHECK(n > 5 && n <= 50);
    setv("MSLD", 1);
    (void)ticks(1000);
    CHECK_EQ(T.ev_state & 0x1ffu, 0x101u); /* what was signalled last is the lid as it is */
}

TEST(a_page_that_stops_being_published_is_one_signal)
{
    u32 n = 0;

    ev_rig();
    for (u32 i = 0; i < 10000; i++) { /* the sampler is gone, the ticks go on */
        NOW++;
        n += smct_event_due(&T, NOW);
    }
    CHECK_EQ(n, 1u);
}

TEST(two_ticks_at_once_give_one_signal)
{
    ev_rig();
    setv("MSLD", 1);
    run_ms(1000);
    T.ev_lock = 1; /* another vCPU is inside */
    CHECK(!smct_event_due(&T, NOW));
    T.ev_lock = 0;
    CHECK(smct_event_due(&T, NOW));
    CHECK(!smct_event_due(&T, NOW));
}
