// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* test_fanctl.c: the EL2 fan controller (openboot/src/fanctl.c, CPUPERF_FANS=1). The pure curve, rate limiter and 'flt ' codec, and the
 * sequencer over the real SMC engine and the scripted fake SMC, whose responder keeps the F0/F1 keys (reads, and writes through a fake
 * session window). No hardware. */
#include "dbg_test.h"
#include "fake_smc.h"
#include "fanctl.h"
#include "smc_engine.h"
#include "smc_proto.h"
#include <string.h>
#include <stdio.h> /* sscanf for the note lines */

#define MN0 1350000
#define MX0 5349000
#define MN1 1458000
#define MX1 5777000

TEST(flt_encode_decode_match_the_walk)
{
    s32 m = 0;

    CHECK_EQ(fan_flt_enc(1350000), 0x44a8c000u); /* F0Mn raw 00c0a844 little-endian */
    CHECK_EQ(fan_flt_enc(5349000), 0x45a72800u); /* F0Mx raw 0028a745 */
    CHECK_EQ(fan_flt_enc(5777000), 0x45b48800u); /* F1Mx raw 0088b445 */
    CHECK_EQ(fan_flt_enc(0), 0u);
    CHECK_EQ(fan_flt_enc(-5), 0u);
    CHECK_EQ(fan_flt_enc(499), 0u);
    CHECK_EQ(fan_flt_enc(1500), 0x40000000u); /* 1.5 rounds to 2 RPM */
    CHECK_EQ(fan_flt_enc(2000), 0x40000000u);
    CHECK(fan_flt_dec(0x44a8c000u, &m));
    CHECK_EQ(m, 1350000);
    CHECK(fan_flt_dec(0x45a72800u, &m));
    CHECK_EQ(m, 5349000);
    CHECK(!fan_flt_dec(0x7f800000u, &m)); /* Inf */
    CHECK(!fan_flt_dec(0xc4a8c000u, &m)); /* negative */
    for (s32 v = 1000; v <= 20000000; v += 1000 * 37) { /* whole RPM round-trips exactly */
        CHECK(fan_flt_dec(fan_flt_enc(v), &m));
        CHECK_EQ(m, v);
    }
}

TEST(curve_is_the_hybrid_table)
{
    CHECK_EQ(fan_curve_m(20000), 1350000);
    CHECK_EQ(fan_curve_m(90000), 1350000); /* <= 90 C: Mn */
    CHECK_EQ(fan_curve_m(92500), 1350000 + (2200000 - 1350000) / 2);
    CHECK_EQ(fan_curve_m(95000), 2200000);
    CHECK_EQ(fan_curve_m(97500), 2200000 + (3455000 - 2200000) / 2);
    CHECK_EQ(fan_curve_m(100000), 3455000);
    CHECK_EQ(fan_curve_m(102500), 3455000 + (5349000 - 3455000) / 2);
    CHECK_EQ(fan_curve_m(105000), 5349000);
    CHECK_EQ(fan_curve_m(120000), 5349000);
    CHECK_EQ(fan_curve_m(INT32_MAX), 5349000);
    for (s32 t = 90000; t < 105000; t += 250) /* never decreasing, no step above 100 RPM per 0.25 C */
        CHECK(fan_curve_m(t + 250) >= fan_curve_m(t) && fan_curve_m(t + 250) - fan_curve_m(t) <= 100000);
}

TEST(unit_target_is_f1_times_1_08_and_clamped)
{
    CHECK_EQ(fan_unit_m(1350000, 0, MN0, MX0), 1350000);
    CHECK_EQ(fan_unit_m(1350000, 1, MN1, MX1), 1458000); /* 1350 x 1.08 */
    CHECK_EQ(fan_unit_m(3455000, 1, MN1, MX1), 3731400); /* 3731.4 */
    CHECK_EQ(fan_unit_m(5349000, 1, MN1, MX1), 5776920); /* 5776.92, whole RPM 5777 = F1Mx */
    CHECK_EQ(fan_flt_enc(fan_unit_m(5349000, 1, MN1, MX1)), fan_flt_enc(MX1));
    CHECK_EQ(fan_unit_m(1000000, 0, MN0, MX0), MN0); /* clamped up */
    CHECK_EQ(fan_unit_m(9000000, 0, MN0, MX0), MX0); /* and down */
    CHECK_EQ(fan_unit_m(9000000, 1, MN1, MX1), MX1);
    CHECK_EQ(fan_unit_m(2000000, 0, MX0, MN0), MN0); /* a swapped pair cannot leave the range */
}

TEST(slew_is_60_up_30_down_per_second)
{
    CHECK_EQ(fan_slew_m(1350000, 5349000, 1000), 1410000);
    CHECK_EQ(fan_slew_m(1350000, 1380000, 1000), 1380000); /* the target is nearer than a step */
    CHECK_EQ(fan_slew_m(3000000, 1350000, 1000), 2970000);
    CHECK_EQ(fan_slew_m(3000000, 2990000, 1000), 2990000);
    CHECK_EQ(fan_slew_m(3000000, 3000000, 1000), 3000000);
    CHECK_EQ(fan_slew_m(1350000, 5349000, 500), 1380000); /* proportional to the time */
    CHECK_EQ(fan_slew_m(1350000, 5349000, 0), 1350000);
    CHECK_EQ(fan_slew_m(1350000, 5349000, 60000), 1350000 + 120000); /* a long gap is capped at 2 s */
    CHECK_EQ(fan_slew_m(3000000, 1350000, 60000), 3000000 - 60000);
}

TEST(rate_limit_is_one_write_per_second_of_a_changed_value)
{
    CHECK(fan_rate_ok(false, 0, 0, 0, 2000000));                 /* the first write */
    CHECK(!fan_rate_ok(true, 1000, 2000000, 1500, 3000000));    /* too soon */
    CHECK(!fan_rate_ok(true, 1000, 2000000, 1999, 3000000));
    CHECK(fan_rate_ok(true, 1000, 2000000, 2000, 3000000));     /* a second later */
    CHECK(fan_rate_ok(true, 1000, 2000000, 5000, 2000001));     /* the slew's small steps still go out */
    CHECK(!fan_rate_ok(true, 1000, 2000000, 5000, 2000000));    /* nothing to write */
    CHECK(fan_rate_ok(true, 9000, 2000000, 100, 4000000));      /* a clock that went back counts as elapsed */
}

TEST(hybrid_takes_over_above_90_for_30_s_or_at_100_at_once)
{
    struct fan_hyb h = {0};
    u64 t = 100000;

    CHECK(!fan_hyb_step(&h, t, INT32_MAX, false)); /* no temperature yet: stays in auto */
    CHECK(!fan_hyb_step(&h, t, 90000, false));     /* 90 is not above 90 */
    for (u32 s = 0; s < 120; s++)
        CHECK(!fan_hyb_step(&h, t += 1000, 90000, false));
    CHECK(!fan_hyb_step(&h, t += 1000, 90001, false)); /* the timer starts here */
    u64 t0 = t;
    for (; t < t0 + 29000;) /* 29 s above 90: still auto */
        CHECK(!fan_hyb_step(&h, t += 1000, 91000, false));
    CHECK(fan_hyb_step(&h, t += 1000, 91000, false)); /* 30 s: take over */
    CHECK_EQ(h.why, (u32)FAN_SW_TAKE);

    struct fan_hyb g = {0};
    t = 5000;
    for (u32 s = 0; s < 20; s++)
        CHECK(!fan_hyb_step(&g, t += 1000, 91000, false));
    CHECK(!fan_hyb_step(&g, t += 1000, 89000, false)); /* a dip below the line restarts the 30 s */
    t0 = t;
    for (; t < t0 + 30000;) /* the timer starts at the first sample above 90 */
        CHECK(!fan_hyb_step(&g, t += 1000, 93000, false));
    CHECK(fan_hyb_step(&g, t += 1000, 93000, false));

    struct fan_hyb n = {0};
    CHECK(!fan_hyb_step(&n, 10, 99999, false));
    CHECK(fan_hyb_step(&n, 20, 100000, false)); /* 100 C: at once */
    CHECK_EQ(n.why, (u32)FAN_SW_TAKE_NOW);
}

TEST(hybrid_hands_back_below_80_for_60_s)
{
    struct fan_hyb h = {.manual = true};
    u64 t = 1000;

    CHECK(fan_hyb_step(&h, t, 85000, false));
    for (u32 s = 0; s < 200; s++) /* 80..90: holds */
        CHECK(fan_hyb_step(&h, t += 1000, 80000, false));
    CHECK(fan_hyb_step(&h, t += 1000, 79999, false)); /* timer starts */
    u64 t0 = t;
    for (; t < t0 + 59000;)
        CHECK(fan_hyb_step(&h, t += 1000, 70000, false));
    CHECK(!fan_hyb_step(&h, t += 1000, 70000, false)); /* 60 s: back to auto */
    CHECK_EQ(h.why, (u32)FAN_SW_GIVE);
    CHECK(!fan_hyb_step(&h, t += 1000, 85000, false)); /* and a warm die alone does not take it back */

    struct fan_hyb g = {.manual = true};
    t = 1000;
    for (u32 s = 0; s < 50; s++)
        CHECK(fan_hyb_step(&g, t += 1000, 70000, false));
    CHECK(fan_hyb_step(&g, t += 1000, 81000, false)); /* a bump above 80 restarts the 60 s */
    t0 = t;
    for (; t < t0 + 60000;)
        CHECK(fan_hyb_step(&g, t += 1000, 70000, false));
    CHECK(!fan_hyb_step(&g, t += 1000, 70000, false));
}

TEST(hybrid_safety_is_manual_at_once_and_holds_the_timers_off)
{
    struct fan_hyb h = {0};

    CHECK(fan_hyb_step(&h, 1000, 40000, true)); /* safety whatever the temperature (HARD) */
    CHECK_EQ(h.why, (u32)FAN_SW_SAFETY);
    CHECK(fan_hyb_step(&h, 2000, 40000, false)); /* and it stays until the 60 s are over */
}

struct say_buf {
    char *b;
    size_t cap, n;
};

static void say_append(void *ctx, const char *line)
{
    struct say_buf *sb = ctx;
    size_t l = strlen(line);
    if (sb->n + l < sb->cap) {
        memcpy(sb->b + sb->n, line, l);
        sb->n += l;
        sb->b[sb->n] = 0;
    }
}

struct key {
    u32 key, val;
    u8 len;
    bool mute;
    u32 wr;
};
static struct fake_smc FS;
static struct smc_engine ENG;
static struct fanctl F;
static struct key K[16];
static u32 NK;
static u8 SHM[8];
static u64 WIN = 0x28de00100ULL;
static u32 WLOG[512], WVAL[512];
static u32 NW;
static u64 NOW;

static void put(u64 win, const u8 *b, u32 n)
{
    CHECK_EQ(win, WIN);
    memcpy(SHM, b, n);
}

static struct key *find(u32 key)
{
    for (u32 i = 0; i < NK; i++)
        if (K[i].key == key && !K[i].mute)
            return &K[i];
    return NULL;
}

static void responder(struct fake_smc *f, u64 msg, void *ctx)
{
    (void)ctx;
    u64 id = (msg >> 12) & 0xf;
    u32 op = (u32)(msg & 0xff), size = (u32)((msg >> 16) & 0xff), key = (u32)(msg >> 32);
    struct key *k = find(key);

    if (!k) { /* an absent key: RESULT 0x84 */
        fake_smc_inject(f, f->now + 100, id << 12 | 0x84);
        return;
    }
    if (op == 0x11u) {
        k->val = 0;
        memcpy(&k->val, SHM, size);
        k->wr++;
        if (NW < 512) {
            WVAL[NW] = k->val;
            WLOG[NW++] = key;
        }
        fake_smc_inject(f, f->now + 100, id << 12);
        return;
    }
    fake_smc_inject(f, f->now + 100, id << 12 | (u64)k->len << 16 | (u64)k->val << 32);
}

static void addk(const char *name, u32 val, u8 len)
{
    K[NK].key = smc_fourcc(name);
    K[NK].val = val;
    K[NK].len = len;
    NK++;
}

static void rig(bool fan1)
{
    memset(&FS, 0, sizeof FS);
    memset(K, 0, sizeof K);
    NK = NW = 0;
    NOW = 1;
    fake_smc_init(&FS, 0);
    fake_smc_set_time(&FS, 1000);
    FS.on_send = responder;
    smc_eng_init(&ENG, fake_smc_xport(&FS), 0, 1);
    fanctl_init(&F, put);
    fanctl_set_window(&F, WIN);
    addk("F0Ac", 0, 4);
    addk("F0Mn", fan_flt_enc(MN0), 4);
    addk("F0Mx", fan_flt_enc(MX0), 4);
    addk("F0Tg", 0, 4);
    addk("F0md", 0, 1);
    if (fan1) {
        addk("F1Ac", 0, 4);
        addk("F1Mn", fan_flt_enc(MN1), 4);
        addk("F1Mx", fan_flt_enc(MX1), 4);
        addk("F1Tg", 0, 4);
        addk("F1md", 0, 1);
    }
}

static void run_ms(u32 ms, s32 t_mc, bool hard)
{
    for (u32 i = 0; i < ms; i++) {
        NOW++;
        fake_smc_set_time(&FS, NOW * 1000);
        smc_eng_pump(&ENG);
        if (FS.nlog > FAKE_SMC_LOG_MAX - 64) /* long runs: the fake keeps a bounded send log */
            FS.nlog = 0;
        fanctl_poll(&F, &ENG, NOW, t_mc, hard, true);
    }
}

static struct key *kk(const char *n)
{
    return find(smc_fourcc(n));
}

static void rig_mode(bool fan1, u32 mode)
{
    rig(fan1);
    fanctl_set_mode(&F, mode);
}

static u32 rpm(const char *n)
{
    s32 m = 0;

    CHECK(fan_flt_dec(kk(n)->val, &m));
    return (u32)(m / 1000);
}

TEST(the_engine_refuses_the_write_opcode_until_it_is_allowed)
{
    rig(true);
    u8 id = 0;
    u64 w = 0x11u | 4ull << 16 | (u64)smc_fourcc("F0Tg") << 32;

    CHECK_EQ(smc_eng_submit(&ENG, w, &id), SMC_ENG_EPERM);
    smc_eng_allow_op(&ENG, 0x11);
    CHECK_EQ(smc_eng_submit(&ENG, w, &id), 0);
    smc_eng_allow_op(&ENG, 0);
    CHECK_EQ(smc_eng_submit(&ENG, 0x17u, &id), SMC_ENG_EPERM); /* only the one opted-in opcode */
}

TEST(before_the_first_temperature_the_smc_stays_in_auto)
{
    rig(true); /* the default mode is auto: the SMC owns the fans */
    CHECK_EQ(F.mode, (u32)FAN_MODE_AUTO);
    run_ms(6000, INT32_MAX, false); /* no t_eff yet: no Mx blast, no md, no target */
    CHECK_EQ(F.state, FAN_ST_RUN);
    CHECK_EQ(F.writes, 0u);
    CHECK_EQ(kk("F0md")->wr + kk("F1md")->wr + kk("F0Tg")->wr + kk("F1Tg")->wr, 0u);
    CHECK(!fanctl_manual(&F));
    CHECK_EQ(F.u[0].mn_m, MN0);
    rig_mode(true, FAN_MODE_CURVE); /* the curve test mode waits for the first temperature too */
    run_ms(4000, INT32_MAX, false);
    CHECK_EQ(F.writes, 0u);
    rig_mode(true, FAN_MODE_CURVE);
    run_ms(2500, INT32_MAX, true); /* only the guard's HARD changes that */
    CHECK_EQ(kk("F0Tg")->val, fan_flt_enc(MX0));
}

TEST(hybrid_leaves_the_fans_to_the_smc_until_the_die_is_hot)
{
    rig_mode(true, FAN_MODE_HYBRID);
    run_ms(100000, 85000, false); /* warm but not hot: auto for good */
    CHECK_EQ(F.writes, 0u);
    CHECK(!F.want_man);
    run_ms(20000, 91000, false); /* hot for 20 s: not yet */
    CHECK_EQ(F.writes, 0u);
    run_ms(25000, 91000, false); /* 45 s: taken over */
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(kk("F1md")->val, 1u);
    CHECK(F.want_man && fanctl_manual(&F));
    CHECK_EQ(F.sw_n, 1u);
    CHECK_EQ(F.sw[0].why, (u32)FAN_SW_TAKE);
    CHECK_EQ(F.sw[0].manual, 1u);
    CHECK_EQ(F.errs, 0u);
    CHECK_EQ(F.rb_bad, 0u);
}

TEST(hybrid_takes_over_at_100_at_once_and_md_comes_before_the_target)
{
    rig_mode(true, FAN_MODE_HYBRID);
    run_ms(2500, 70000, false);
    CHECK_EQ(F.writes, 0u);
    run_ms(2500, 100000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(F.sw[0].why, (u32)FAN_SW_TAKE_NOW);
    u32 imd = 99, itg = 99;
    for (u32 i = 0; i < NW; i++) {
        if (WLOG[i] == smc_fourcc("F0md"))
            imd = i;
        if (WLOG[i] == smc_fourcc("F0Tg") && itg == 99)
            itg = i;
    }
    CHECK(imd < itg);
}

TEST(a_takeover_starts_from_the_actual_speed_and_never_jumps)
{
    rig_mode(true, FAN_MODE_HYBRID);
    kk("F0Ac")->val = fan_flt_enc(3000000);
    run_ms(1800, 100000, false); /* the curve wants 3455 at 100 C; the fan is at 3000: it climbs 60 RPM/s from there */
    CHECK_EQ(rpm("F0Tg"), 3060u);
    kk("F0Ac")->val = fan_flt_enc(3455000);
    rig_mode(true, FAN_MODE_HYBRID);
    kk("F0Ac")->val = fan_flt_enc(4000000);
    run_ms(1800, 100000, false); /* above the curve: down 30 RPM/s */
    CHECK_EQ(rpm("F0Tg"), 3970u);
}

TEST(the_target_ramps_at_60_up_30_down_and_writes_once_a_second)
{
    rig_mode(true, FAN_MODE_CURVE);
    run_ms(3000, 40000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(rpm("F0Tg"), 1350u);
    CHECK_EQ(rpm("F1Tg"), 1458u);
    u32 n0 = NW;
    run_ms(60000, 100000, false); /* 100 C: curve 3455; 1350 -> 3455 at 60 RPM/s takes 35 s */
    u32 last = 1350, nf0 = 0;
    for (u32 i = n0; i < NW; i++) {
        if (WLOG[i] != smc_fourcc("F0Tg"))
            continue;
        s32 m = 0;
        CHECK(fan_flt_dec(WVAL[i], &m));
        u32 r = (u32)(m / 1000);
        CHECK(r >= last && r - last <= 60); /* never a jump, never down on the way up */
        last = r;
        nf0++;
    }
    CHECK(nf0 >= 34 && nf0 <= 36); /* one write per second while it moves, none once it has arrived */
    CHECK_EQ(rpm("F0Tg"), 3455u);
    CHECK_EQ(rpm("F1Tg"), 3731u); /* 1.08 x 3455 */
    n0 = NW;
    run_ms(80000, 85000, false); /* curve 1350 again: down 30 RPM/s, 2105 / 30 = 70 s */
    last = 3455;
    for (u32 i = n0; i < NW; i++) {
        if (WLOG[i] != smc_fourcc("F0Tg"))
            continue;
        s32 m = 0;
        CHECK(fan_flt_dec(WVAL[i], &m));
        u32 r = (u32)(m / 1000);
        CHECK(r <= last && last - r <= 30);
        last = r;
    }
    CHECK_EQ(rpm("F0Tg"), 1350u);
    CHECK_EQ(rpm("F1Tg"), 1458u);
    CHECK_EQ(F.errs, 0u);
    CHECK_EQ(F.rb_bad, 0u);
}

TEST(safety_goes_straight_to_max_without_slew)
{
    rig_mode(true, FAN_MODE_CURVE);
    run_ms(3000, 40000, false);
    run_ms(2100, 105000, false); /* t_eff >= 105 C: Mx, the one allowed jump */
    CHECK_EQ(kk("F0Tg")->val, fan_flt_enc(MX0));
    CHECK_EQ(kk("F1Tg")->val, fan_flt_enc(MX1));
    CHECK(F.max_now);
    run_ms(1500, 104000, false); /* below 105 C the slew takes over, down from Mx at 30 RPM/s */
    CHECK(!F.max_now);
    CHECK_EQ(rpm("F0Tg"), 5349u - 30u);
    rig_mode(true, FAN_MODE_CURVE);
    run_ms(3000, 40000, false);
    run_ms(2100, 40000, true); /* the guard is HARD */
    CHECK_EQ(kk("F0Tg")->val, fan_flt_enc(MX0));
    run_ms(1100, 40000, false);
    CHECK_EQ(rpm("F0Tg"), 5349u - 30u);
}

/* stale or missing data is not a safety event (owner review 2026-11-15): no takeover, no Mx, no release */
TEST(stale_data_in_manual_curve_mode_does_not_jump)
{
    rig_mode(true, FAN_MODE_CURVE);
    run_ms(3000, 40000, false);
    CHECK_EQ(rpm("F0Tg"), 1350u);
    u32 w = kk("F0Tg")->wr;
    run_ms(2100, INT32_MAX, false); /* stale after a first temperature: no max_now, no jump */
    CHECK(!F.max_now);
    CHECK(kk("F0Tg")->wr > w); /* the manual curve keeps its documented slew toward the top */
    CHECK(rpm("F0Tg") < 5349u); /* ... but slew-limited, never the Mx jump */
}

TEST(stale_data_in_hybrid_does_not_take_over)
{
    rig_mode(true, FAN_MODE_HYBRID);
    run_ms(5000, 60000, false);
    CHECK_EQ(F.writes, 0u);
    run_ms(2500, INT32_MAX, false); /* stale: the SMC keeps the fans, no manufactured safety */
    CHECK_EQ(F.writes, 0u);
    CHECK(!fanctl_manual(&F));
    CHECK_EQ(F.sw_n, 0u);
}

TEST(hybrid_hands_back_after_60_s_below_80_and_says_so)
{
    rig_mode(true, FAN_MODE_HYBRID);
    run_ms(2500, 100000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    run_ms(100000, 85000, false); /* 80..90 C: it keeps the fans, at the slewed minimum */
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(rpm("F0Tg"), 1350u);
    run_ms(55000, 75000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    run_ms(8000, 75000, false);
    CHECK_EQ(kk("F0md")->val, 0u);
    CHECK_EQ(kk("F1md")->val, 0u);
    CHECK(!fanctl_manual(&F));
    CHECK_EQ(F.sw_n, 2u);
    CHECK_EQ(F.sw[1].why, (u32)FAN_SW_GIVE);
    CHECK_EQ(F.sw[1].manual, 0u);
    u32 w = kk("F0Tg")->wr;
    run_ms(20000, 85000, false);
    CHECK_EQ(kk("F0Tg")->wr, w); /* auto writes no target */
    CHECK_EQ(kk("F0md")->val, 0u);
}

TEST(max_mode_and_auto_mode)
{
    rig_mode(true, FAN_MODE_CURVE);
    run_ms(3000, 40000, false);
    fanctl_set_mode(&F, FAN_MODE_MAX);
    run_ms(1500, 40000, false);
    CHECK_EQ(kk("F1Tg")->val, fan_flt_enc(MX1));
    CHECK(F.max_now);
    fanctl_set_mode(&F, FAN_MODE_AUTO);
    run_ms(1500, 40000, false);
    CHECK_EQ(kk("F0md")->val, 0u);
    CHECK_EQ(kk("F1md")->val, 0u);
    u32 w = kk("F0Tg")->wr;
    run_ms(3000, 60000, false); /* cool: the early override does not engage, auto writes no target */
    CHECK_EQ(kk("F0Tg")->wr, w);
    run_ms(3000, 103000, false); /* hot: the early override takes the fans in AUTO */
    CHECK(kk("F0Tg")->wr > w);
    CHECK_EQ(kk("F0md")->val, 1u);
    fanctl_set_mode(&F, FAN_MODE_CURVE);
    run_ms(3000, 105000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(kk("F0Tg")->val, fan_flt_enc(MX0));
    fanctl_set_mode(&F, FAN_MODE_HYBRID); /* hybrid continues from manual: and holds it until the 60 s below 80 C */
    run_ms(3000, 70000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
}

/* Owner review 2026-11-15: EVERY accepted fan target change (not only the first per fan) is a deferred console event,
 * bounded by the SMC's >= 1 s write rate. */
TEST(every_accepted_fan_target_change_is_a_deferred_event)
{
    static char buf[8192];
    u32 sw_said = 0, tg_said = 0;

    rig(true);
    kk("F0Ac")->val = fan_flt_enc(1350000);
    run_ms(20000, 100000, false); /* AUTO + the early override: 1350 -> Mx at 800 RPM/s, one write per second */
    struct say_buf sb = {buf, sizeof buf, 0};
    /* count the actual accepted F0Tg writes */
    u32 wf0 = 0;
    for (u32 i = 0; i < NW; i++)
        if (WLOG[i] == smc_fourcc("F0Tg"))
            wf0++;
    CHECK(wf0 >= 4 && wf0 <= 6); /* the slew: ~5 writes to Mx */
    u32 n = 0, total = 0;
    do { /* the drain is bounded per call (8 lines); page until everything is printed */
        n = fanctl_notes(&F, &sw_said, &tg_said, say_append, &sb);
        total += n;
    } while (n != 0);
    CHECK(total >= 5); /* the engage switch + the first-target events + the target changes */
    u32 lines = 0, last = 0;
    for (const char *p = buf; (p = strstr(p, "fanctl: f0 tg=")) != NULL; p++) {
        u32 v = 0;
        sscanf(p, "fanctl: f0 tg=%u", &v);
        lines++;
        if (last)
            CHECK(v >= last && v - last <= 800); /* the slew steps, in order, no duplicates */
        last = v;
    }
    CHECK_EQ(lines, wf0); /* every accepted F0 target change, none missed, none duplicated */
    CHECK(strstr(buf, "EARLY OVERRIDE engaged") != NULL);
    CHECK_EQ(fanctl_notes(&F, &sw_said, &tg_said, say_append, &sb), 0u); /* exactly-once: a second drain is silent */
}

TEST(the_park_hook_hands_the_fans_back_once)
{
    rig_mode(true, FAN_MODE_CURVE);
    run_ms(3000, 40000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    fanctl_release(&F);
    fanctl_release(&F);
    run_ms(1200, 40000, false);
    CHECK_EQ(kk("F0md")->val, 0u);
    CHECK_EQ(kk("F1md")->val, 0u);
    CHECK_EQ(kk("F0md")->wr, 2u);
    run_ms(3000, 110000, false);
    CHECK_EQ(kk("F0md")->val, 0u); /* a hot machine does not take them back: only a monitor command does */
}

TEST(a_missing_second_fan_is_skipped)
{
    rig_mode(false, FAN_MODE_CURVE);
    run_ms(3000, 40000, false);
    CHECK_EQ(F.state, FAN_ST_RUN);
    CHECK(F.u[0].present);
    CHECK(!F.u[1].present);
    CHECK_EQ(kk("F0md")->val, 1u);
    for (u32 i = 0; i < NW; i++)
        CHECK(WLOG[i] != smc_fourcc("F1md") && WLOG[i] != smc_fourcc("F1Tg"));
}

TEST(no_session_or_busy_host_sends_nothing)
{
    rig(true);
    fanctl_set_window(&F, 0);
    run_ms(100, 40000, false);
    CHECK_EQ(FS.nlog, 0u);
    CHECK_EQ(F.state, FAN_ST_IDLE);
    fanctl_set_window(&F, WIN);
    for (u32 i = 0; i < 50; i++) {
        NOW++;
        fake_smc_set_time(&FS, NOW * 1000);
        smc_eng_pump(&ENG);
        fanctl_poll(&F, &ENG, NOW, 40000, false, false); /* the host has a key of its own in flight */
    }
    CHECK_EQ(FS.nlog, 0u);
    run_ms(3000, 40000, false);
    CHECK_EQ(F.state, FAN_ST_RUN);
}

TEST(unreadable_limits_fail_closed_and_a_command_restarts)
{
    rig_mode(true, FAN_MODE_CURVE);
    for (u32 i = 0; i < NK; i++)
        K[i].mute = true;
    run_ms(3000, 40000, false);
    CHECK_EQ(F.state, FAN_ST_FAIL);
    CHECK_EQ(F.writes, 0u);
    u32 sent = FS.nlog;
    run_ms(500, 40000, false);
    CHECK_EQ(FS.nlog, sent); /* no traffic in FAIL */
    for (u32 i = 0; i < NK; i++)
        K[i].mute = false;
    fanctl_set_mode(&F, FAN_MODE_CURVE);
    run_ms(4000, 40000, false);
    CHECK_EQ(F.state, FAN_ST_RUN);
    CHECK_EQ(kk("F0md")->val, 1u);
}

TEST(why_polls_and_first_write_events)
{
    rig_mode(true, FAN_MODE_CURVE);
    CHECK_EQ(F.why, FAN_WHY_NO_ENGINE);
    fanctl_poll(&F, NULL, 5, 40000, false, true);
    CHECK_EQ(F.polls, 1u);
    CHECK_EQ(F.why, FAN_WHY_NO_ENGINE);
    fanctl_set_window(&F, 0);
    run_ms(2, 40000, false);
    CHECK_EQ(F.why, FAN_WHY_NO_WINDOW);
    fanctl_set_window(&F, WIN);
    NOW++;
    fanctl_poll(&F, &ENG, NOW, 40000, false, false);
    CHECK_EQ(F.why, FAN_WHY_BUSY);
    run_ms(3000, 40000, false);
    CHECK_EQ(F.why, FAN_WHY_NONE);
    CHECK(F.polls > 3000u);
    CHECK_EQ(F.ev_mask, 3u);
    CHECK_EQ(F.ev_tg[0], MN0);
    CHECK_EQ(F.errs, 0u);
}

TEST(the_first_failed_operation_is_kept)
{
    rig_mode(true, FAN_MODE_CURVE);
    K[1].mute = true; /* F0Mn */
    run_ms(3000, 40000, false);
    CHECK(F.errs >= 1u);
    CHECK_EQ(F.err_fan, 0u);
    CHECK(F.err_rc != 0);
    CHECK(!F.u[0].present && F.u[1].present);
}

/* ---- the early override (default mode AUTO; maintainer 2026-11-15: fans first and fast) ---- */

TEST(early_curve_is_linear_min_at_88c_max_by_100c)
{
    CHECK_EQ(FAN_EARLY_MC, 88000);
    CHECK_EQ(FAN_EARLY_FULL_MC, 100000);
    CHECK_EQ(FAN_EARLY_GIVE_MC, 80000);
    CHECK_EQ(FAN_EARLY_GIVE_MS, 60000u);
    CHECK_EQ(FAN_EARLY_UP_M, 800);
    CHECK_EQ(FAN_EARLY_DOWN_M, 400);
    CHECK_EQ(fan_early_m(INT32_MIN), FAN_F0_MIN_M);
    CHECK_EQ(fan_early_m(88000), FAN_F0_MIN_M); /* the start: Mn */
    CHECK_EQ(fan_early_m(94000), FAN_F0_MIN_M + (s32)((s64)(FAN_F0_MAX_M - FAN_F0_MIN_M) * 6000 / 12000));
    CHECK_EQ(fan_early_m(94000), 3349500);
    CHECK_EQ(fan_early_m(100000), FAN_F0_MAX_M);
    CHECK_EQ(fan_early_m(120000), FAN_F0_MAX_M);
    CHECK_EQ(fan_early_m(INT32_MAX), FAN_F0_MAX_M); /* no temperature: the top */
    for (s32 t = 88000; t < 100000; t += 250) /* never decreasing */
        CHECK(fan_early_m(t + 250) >= fan_early_m(t));
}

TEST(early_slew_is_800_up_400_down_per_second)
{
    CHECK_EQ(fan_eslew_m(1350000, 5349000, 1000), 2150000);  /* +800 RPM/s */
    CHECK_EQ(fan_eslew_m(1350000, 1400000, 1000), 1400000);  /* the target is nearer than a step */
    CHECK_EQ(fan_eslew_m(3000000, 1350000, 1000), 2600000);  /* -400 RPM/s */
    CHECK_EQ(fan_eslew_m(3000000, 2950000, 1000), 2950000);
    CHECK_EQ(fan_eslew_m(1350000, 5349000, 500), 1750000);   /* proportional to the time */
    CHECK_EQ(fan_eslew_m(1350000, 5349000, 0), 1350000);
    CHECK_EQ(fan_eslew_m(1350000, 5349000, 60000), 1350000 + 800000 * 2); /* a long gap is capped at 2 s */
    CHECK_EQ(fan_eslew_m(3000000, 1350000, 60000), 3000000 - 400000 * 2);
}

TEST(early_step_engages_at_once_at_88c)
{
    struct fan_early e = {0};
    u64 t = 1000;

    CHECK(!fan_early_step(&e, t, 87999));
    CHECK(!fan_early_step(&e, t + 100000, 87999));
    CHECK(!fan_early_step(&e, t, INT32_MAX)); /* no temperature: nothing */
    CHECK(fan_early_step(&e, t, 88000));      /* at once, no timer */
    CHECK_EQ(e.why, (u32)FAN_SW_EARLY_HOT);
    CHECK(fan_early_step(&e, t + 1, 88000));
    e = (struct fan_early){0};
    CHECK(fan_early_step(&e, t, 120000));
}

TEST(early_step_hands_back_below_80c_for_60s)
{
    struct fan_early e = {.on = true};
    u64 t = 1000;

    CHECK(fan_early_step(&e, t, 85000));
    for (u32 s = 0; s < 200; s++) /* 80..88 C: holds */
        CHECK(fan_early_step(&e, t += 1000, 80000));
    CHECK(fan_early_step(&e, t += 1000, 79999)); /* the timer starts */
    u64 t0 = t;
    for (; t < t0 + 59000;)
        CHECK(fan_early_step(&e, t += 1000, 70000));
    CHECK(!fan_early_step(&e, t += 1000, 70000)); /* 60 s: back to auto */
    CHECK_EQ(e.why, (u32)FAN_SW_EARLY_GIVE);
    CHECK(!fan_early_step(&e, t += 1000, 85000)); /* and a warm die alone does not take it back */

    struct fan_early g = {.on = true};
    t = 1000;
    for (u32 s = 0; s < 50; s++)
        CHECK(fan_early_step(&g, t += 1000, 70000));
    CHECK(fan_early_step(&g, t += 1000, 81000)); /* a bump above 80 restarts the 60 s */
    t0 = t;
    for (; t < t0 + 60000;)
        CHECK(fan_early_step(&g, t += 1000, 70000));
    CHECK(!fan_early_step(&g, t += 1000, 70000));

    struct fan_early n = {.on = true}; /* a blind round restarts the give-back timer: 60 s of valid samples */
    t = 100000;
    CHECK(fan_early_step(&n, t, 70000));            /* the timer starts at 100000 */
    CHECK(fan_early_step(&n, t + 1000, INT32_MAX)); /* blind: holds the state, the timer restarts */
    CHECK(fan_early_step(&n, t + 60000, 70000));    /* the timer starts again at 160000 */
    CHECK(fan_early_step(&n, t + 119000, 70000));   /* 59 s of valid samples: still on */
    CHECK(!fan_early_step(&n, t + 120000, 70000));  /* 60 s of valid samples: off */
}

/* ---- the early override's downward hysteresis (owner follow-up 2026-11-15: THERMAL-SMOOTH-1 passed,
 * the remaining defect is the audible repeated fan up/down under sustained load): after the override
 * has raised the target, a decrease is admitted only 5 C below the temperature that produced the
 * current target and 30 s after the last raise, then moves at 50 RPM/s; the up-ramp stays 800 RPM/s ---- */

TEST(early_downward_step_is_gated_on_5c_below_the_anchor_and_a_30s_hold)
{
    struct fan_early e = {0};
    s32 cur = fan_ehys_m(&e, FAN_F0_MIN_M, 0, 100000, 1000); /* the takeover at 100 C: the anchor and the hold are learned */
    CHECK_EQ(e.anchor_mc, 100000);
    CHECK_EQ(cur, FAN_F0_MIN_M + 800000); /* the up-ramp is unchanged: one 800 RPM step */
    for (u32 i = 2; i <= 5; i++)
        cur = fan_ehys_m(&e, cur, i * 1000, 100000, 1000); /* Mx; the last raise was at t=4000 */
    CHECK_EQ(cur, FAN_F0_MAX_M);

    CHECK_EQ(fan_ehys_m(&e, cur, 3600000, 96000, 1000), (s32)FAN_F0_MAX_M); /* 4 C below the anchor: never, however long the hold */

    struct fan_early g = {0};
    cur = fan_ehys_m(&g, FAN_F0_MIN_M, 0, 100000, 1000);
    for (u32 i = 2; i <= 5; i++)
        cur = fan_ehys_m(&g, cur, i * 1000, 100000, 1000);
    CHECK_EQ(cur, FAN_F0_MAX_M);
    CHECK_EQ(fan_ehys_m(&g, cur, 25000, 95000, 1000), (s32)FAN_F0_MAX_M);     /* 5 C below but 21 s after the raise: held */
    CHECK_EQ(fan_ehys_m(&g, cur, 34999, 95000, 1000), (s32)FAN_F0_MAX_M);     /* 29.999 s: held */
    CHECK_EQ(fan_ehys_m(&g, cur, 35000, 95000, 1000), (s32)(FAN_F0_MAX_M - 50000)); /* exactly 30 s: one 50 RPM step */
}

TEST(early_downward_admitted_steps_track_a_sustained_cooldown_at_50_rpm_a_second)
{
    struct fan_early e = {0};
    s32 cur = FAN_F0_MIN_M;
    u64 t = 0;
    for (u32 i = 0; i < 5; i++) { cur = fan_ehys_m(&e, cur, t, 100000, 1000); t += 1000; }
    CHECK_EQ(cur, (s32)FAN_F0_MAX_M); /* the last raise was at t=4000 */
    u32 steps = 0;
    for (u32 s = 0; s < 120; s++) { /* 2 min: the die cools 1 C every second from 95 C */
        s32 next = fan_ehys_m(&e, cur, t, 95000 - (s32)s * 1000, 1000);
        CHECK(cur - next <= 50000); /* never faster than 50 RPM/s downward */
        if (next != cur) {
            CHECK(cur - next == 50000 || next == fan_early_m(95000 - (s32)s * 1000)); /* one 50 RPM step, the last one partial onto the curve */
            steps++;
        }
        cur = next;
        t += 1000;
    }
    CHECK_EQ(cur, FAN_F0_MIN_M); /* the floor, reached by an uninterrupted 50 RPM/s descent */
    CHECK(steps >= 79u);         /* ~80 steps in a row: a sustained cooldown keeps stepping, not one step per 30 s hold */
}

TEST(early_temperature_recovery_reraises_at_once_and_resets_the_hold)
{
    struct fan_early e = {0};
    s32 cur = FAN_F0_MIN_M;
    u64 t = 0;
    for (u32 i = 0; i < 5; i++) { cur = fan_ehys_m(&e, cur, t, 100000, 1000); t += 1000; }
    CHECK_EQ(cur, (s32)FAN_F0_MAX_M);
    for (u32 s = 0; s < 60; s++)
        cur = fan_ehys_m(&e, cur, t += 1000, 95000 - (s32)s * 1000, 1000); /* the admitted cooldown steps down */
    CHECK(cur <= FAN_F0_MAX_M - 50000 * 25);
    s32 up = fan_ehys_m(&e, cur, t += 1000, 99000, 1000); /* the load is back: no hold, no slope gate on the way up */
    CHECK_EQ(up, cur + 800000); /* one fast 800 RPM step at once */
    CHECK_EQ(e.anchor_mc, 99000);
    CHECK_EQ(fan_ehys_m(&e, up, t += 1000, 97000, 1000), up); /* a dip right after the raise: the fresh hold blocks any decrease */
}

TEST(early_blind_samples_freeze_the_target_and_do_not_advance_the_hysteresis_timers)
{
    struct fan_early e = {0};
    s32 cur = FAN_F0_MIN_M;
    u64 t = 0;
    for (u32 i = 0; i < 5; i++) { cur = fan_ehys_m(&e, cur, t, 100000, 1000); t += 1000; }
    CHECK_EQ(cur, FAN_F0_MAX_M); /* the last raise was at t=4000 */
    for (u32 s = 0; s < 20; s++) { /* 20 s of bad samples: frozen, no synthesized decrease */
        CHECK_EQ(fan_ehys_m(&e, cur, t += 1000, INT32_MAX, 1000), cur);
        CHECK_EQ(e.anchor_mc, 100000);
    }
    CHECK_EQ(fan_ehys_m(&e, cur, 34000, 95000, 1000), (s32)(FAN_F0_MAX_M - 50000)); /* the 30 s hold still runs from the last valid raise */
}

TEST(early_handback_with_the_hysteresis_still_needs_60s_of_valid_samples_below_80c)
{
    struct fan_early e = {.on = true};
    s32 cur = 2000000;
    u64 t = 100000;
    cur = fan_ehys_m(&e, cur, t, 85000, 1000); /* engaged at 85 C: the anchor learns, the hold starts */
    CHECK_EQ(e.anchor_mc, 85000);
    CHECK_EQ(cur, 2000000); /* 85 C is inside the band: no decrease at once */
    for (u32 s = 0; s < 29; s++) {
        t += 1000;
        CHECK(fan_early_step(&e, t, 70000));
        cur = fan_ehys_m(&e, cur, t, 70000, 1000);
    }
    t += 1000;
    CHECK(fan_early_step(&e, t, INT32_MAX)); /* a bad sample: the override holds, the give-back timer restarts */
    CHECK_EQ(fan_ehys_m(&e, cur, t, INT32_MAX, 1000), cur);
    for (u32 s = 0; s < 59; s++) {
        t += 1000;
        CHECK(fan_early_step(&e, t, 70000));
    }
    t += 1000;
    CHECK(fan_early_step(&e, t, 70000)); /* 59 s of valid samples after the blind round: still on */
    t += 1000;
    CHECK(!fan_early_step(&e, t, 70000)); /* 60 s of valid samples below 80 C: back to the SMC */
    CHECK_EQ(e.why, (u32)FAN_SW_EARLY_GIVE);
}

TEST(nothing_is_written_in_auto_below_88c_however_warm)
{
    rig(true);
    kk("F0Ac")->val = fan_flt_enc(1350000);
    run_ms(130000, 87999, false);
    run_ms(60000, 60000, false);
    CHECK_EQ(F.state, FAN_ST_RUN);
    CHECK_EQ(F.writes, 0u);
    CHECK_EQ(kk("F0md")->wr + kk("F1md")->wr + kk("F0Tg")->wr + kk("F1Tg")->wr, 0u);
    CHECK(!fanctl_manual(&F));
    CHECK_EQ(F.sw_n, 0u);
    CHECK(F.reads > 100u);
    CHECK_EQ(F.u[0].md_rd, 0); /* the real mode register is read once a cycle */
    CHECK_EQ(F.u[1].md_rd, 0);
}

TEST(early_override_engages_at_once_at_88c_and_ramps_at_800_rpm_a_second)
{
    rig(true);
    kk("F0Ac")->val = fan_flt_enc(1500000);
    kk("F1Ac")->val = fan_flt_enc(1600000);
    run_ms(5000, 87999, false);
    CHECK_EQ(F.writes, 0u);
    CHECK(!F.early.on);
    u32 n0 = NW;
    run_ms(2000, 89000, false); /* 89 C: engaged at once */
    CHECK(F.early.on);
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(kk("F1md")->val, 1u);
    CHECK(fanctl_manual(&F));
    CHECK_EQ(F.sw_n, 1u);
    CHECK_EQ(F.sw[0].why, (u32)FAN_SW_EARLY_HOT);
    CHECK_EQ(F.sw[0].manual, 1u);
    /* the curve at 89 C wants 1683; the slew starts at F0Ac 1500 and covers the distance in one
     * step: exactly one F0Tg write */
    u32 nf0 = 0;
    s32 first_m = 0;
    for (u32 i = n0; i < NW; i++) {
        if (WLOG[i] != smc_fourcc("F0Tg"))
            continue;
        if (!nf0)
            CHECK(fan_flt_dec(WVAL[i], &first_m));
        nf0++;
    }
    CHECK_EQ(nf0, 1u);
    CHECK_EQ(first_m, 1683000); /* the flt codec rounds to whole RPM: 1683 */
    CHECK_EQ(rpm("F0Tg"), 1683u);
    CHECK_EQ(rpm("F1Tg"), 1818u); /* F1 = F0 x 1.08 */
    CHECK_EQ(F.errs, 0u);
    CHECK_EQ(F.rb_bad, 0u);
    u32 w = kk("F0Tg")->wr;
    run_ms(20000, 89000, false); /* the target is unchanged: no more F0Tg writes */
    CHECK_EQ(kk("F0Tg")->wr, w);
}

TEST(early_override_reaches_max_in_seconds_at_100c)
{
    rig(true);
    kk("F0Ac")->val = fan_flt_enc(1350000);
    u32 n0 = NW;
    run_ms(3000, 100000, false); /* engaged; the curve is Mx already; the slew climbs 800 RPM/s */
    run_ms(6000, 100000, false); /* Mx in ~5 s, one write per second, never a jump */
    u32 nf0 = 0;
    for (u32 i = n0; i < NW; i++) {
        if (WLOG[i] != smc_fourcc("F0Tg"))
            continue;
        s32 m = 0;
        CHECK(fan_flt_dec(WVAL[i], &m));
        u32 want = 1350u + 800u * (nf0 + 1u);
        if (want > 5349u)
            want = 5349u;
        CHECK_EQ((u32)(m / 1000), want);
        nf0++;
    }
    CHECK_EQ(nf0, 5u);
    CHECK_EQ(kk("F0Tg")->val, fan_flt_enc(MX0)); /* clamped at Mx */
    CHECK_EQ(kk("F1Tg")->val, fan_flt_enc(MX1));
}

TEST(early_override_release_needs_60s_below_80_and_says_so)
{
    rig(true);
    run_ms(2500, 89000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    run_ms(100000, 85000, false); /* 80..88: it keeps the fans; 85 C is inside the 5 C band below the 89 C
                                   * anchor, so the hysteresis holds the target at the raised level */
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(rpm("F0Tg"), 1683u); /* held, not slewed down */
    run_ms(55000, 75000, false); /* 75 C is below the band: the target steps down at 50 RPM/s */
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(rpm("F0Tg"), 1350u); /* the curve floor, reached by the slow descent */
    run_ms(8000, 75000, false);
    CHECK_EQ(kk("F0md")->val, 0u);
    CHECK_EQ(kk("F1md")->val, 0u);
    CHECK(!fanctl_manual(&F));
    CHECK_EQ(F.sw_n, 2u);
    CHECK_EQ(F.sw[1].why, (u32)FAN_SW_EARLY_GIVE);
    CHECK_EQ(F.sw[1].manual, 0u);
    u32 w = kk("F0Tg")->wr, m = kk("F0md")->wr;
    run_ms(30000, 75000, false);
    CHECK_EQ(kk("F0Tg")->wr, w); /* auto writes nothing */
    CHECK_EQ(kk("F0md")->wr, m);
    CHECK_EQ(F.errs, 0u);
}

TEST(auto_safety_is_still_max_at_once_at_105c)
{
    rig(true);
    run_ms(3000, 89000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    run_ms(2000, 105000, false); /* t_eff >= 105 C: Mx, the one allowed jump */
    CHECK_EQ(kk("F0Tg")->val, fan_flt_enc(MX0));
    CHECK_EQ(kk("F1Tg")->val, fan_flt_enc(MX1));
    CHECK(F.max_now);
    run_ms(1500, 94000, false); /* below 105 C the hysteresis takes over: Mx holds through the 30 s hold */
    CHECK(!F.max_now);
    CHECK_EQ(rpm("F0Tg"), 5349u);
    run_ms(30000, 94000, false); /* the hold is over and 94 C is 5 C below the jump's 100 C anchor */
    u32 down = 5349u - rpm("F0Tg");
    CHECK(down >= 50u && down <= 50u * 30u && down % 50u == 0); /* the descent began: 50 RPM/s steps, never the old 400 RPM/s slew */
}

TEST(auto_guard_emerg_is_still_max_at_once)
{
    rig(true);
    run_ms(3000, 89000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    run_ms(2000, 40000, true); /* the guard is EMERG */
    CHECK_EQ(kk("F0Tg")->val, fan_flt_enc(MX0));
    run_ms(1100, 40000, false);
    CHECK_EQ(rpm("F0Tg"), 5349u); /* the hysteresis holds Mx: no decrease inside the 30 s hold */
    run_ms(45000, 40000, false); /* the hold is over; 40 C is far below the jump's 100 C anchor */
    u32 down = 5349u - rpm("F0Tg");
    CHECK(down >= 50u * 10u && down <= 50u * 20u && down % 50u == 0); /* seconds' worth of 50 RPM/s steps, never the old 400 RPM/s slew */
}

TEST(auto_stale_data_holds_the_override_without_max_or_release)
{
    rig(true);
    kk("F0Ac")->val = fan_flt_enc(2000000);
    run_ms(3000, 94000, false); /* engaged; the slew climbs toward the 94 C curve target */
    CHECK_EQ(kk("F0md")->val, 1u);
    u32 w = kk("F0Tg")->wr;
    s32 tg = kk("F0Tg")->val;
    run_ms(5000, INT32_MAX, false); /* stale: holds the override, no new max, no release, no writes */
    CHECK_EQ(kk("F0md")->val, 1u);
    CHECK_EQ(kk("F0Tg")->val, tg);
    CHECK_EQ(kk("F0Tg")->wr, w);
    CHECK(!F.max_now);
    run_ms(61000, 70000, false); /* 61 s of valid <80 C samples: the give-back completes */
    CHECK_EQ(kk("F0md")->val, 0u);
    CHECK_EQ(F.sw_n, 2u);
    CHECK_EQ(F.sw[1].why, (u32)FAN_SW_EARLY_GIVE);
}

/* The remaining defect after THERMAL-SMOOTH-1 (owner follow-up 2026-11-15): the audible repeated fan
 * up/down under sustained load. A long hover around the curve must not move the target down or up
 * with the noise: the target reaches the pattern's peak and freezes there for good. */
TEST(early_override_hovering_around_the_curve_does_not_oscillate)
{
    static const s32 pat[8] = {92000, 96000, 94000, 93000, 95000, 94000, 92500, 95800}; /* 92..96 C around 94 C */
    rig(true);
    kk("F0Ac")->val = fan_flt_enc(1350000);
    u32 n0 = NW;
    for (u32 s = 0; s < 360; s++) /* 6 min of the hover: the settle */
        run_ms(1000, pat[s % 8], false);
    CHECK(F.early.on);
    u32 writes = 0;
    s32 last = 0;
    for (u32 i = n0; i < NW; i++) {
        if (WLOG[i] != smc_fourcc("F0Tg"))
            continue;
        s32 m = 0;
        CHECK(fan_flt_dec(WVAL[i], &m));
        if (writes)
            CHECK(m >= last); /* every write so far is upward: the noise never pumped a down/up cycle */
        last = m;
        writes++;
    }
    CHECK(writes >= 5u);
    CHECK_EQ(last / 1000, 4016); /* the curve's peak at the pattern's 96 C */
    u32 w = kk("F0Tg")->wr;
    for (u32 s = 360; s < 1800; s++) /* 24 min more of the same hover */
        run_ms(1000, pat[s % 8], false);
    CHECK_EQ(kk("F0Tg")->wr, w); /* not a single target change in 24 min of +-2 C noise */
    CHECK_EQ(rpm("F0Tg"), 4016u); /* the frozen target: the curve's peak at 96 C ... */
    CHECK_EQ(last / 1000, 4016);  /* ... exactly the last write of the settle */
    CHECK_EQ(rpm("F1Tg"), 4337u); /* F1 = F0 x 1.08, unchanged */
    CHECK_EQ(kk("F0md")->val, 1u); /* the override stays engaged: no give-back above 80 C */
    CHECK_EQ(F.errs, 0u);
    CHECK_EQ(F.rb_bad, 0u);
}

TEST(hybrid_blind_round_restarts_the_takeover_timer)
{
    struct fan_hyb h = {0};
    u64 t = 1000;

    for (u32 i = 0; i < 29; i++)
        CHECK(!fan_hyb_step(&h, t += 1000, 91000, false));
    CHECK(!fan_hyb_step(&h, t += 1000, INT32_MAX, false)); /* blind: the 30 s timer restarts */
    for (u32 i = 0; i < 29; i++)
        CHECK(!fan_hyb_step(&h, t += 1000, 91000, false));
    CHECK(!fan_hyb_step(&h, t += 1000, 91000, false)); /* 30 s of valid samples: not yet */
    CHECK(fan_hyb_step(&h, t += 1000, 91000, false));  /* 30 s + 1: takes over */
    CHECK_EQ(h.why, (u32)FAN_SW_TAKE);

    struct fan_hyb g = {.manual = true};
    t = 1000;
    for (u32 i = 0; i < 59; i++)
        CHECK(fan_hyb_step(&g, t += 1000, 70000, false));
    CHECK(fan_hyb_step(&g, t += 1000, INT32_MAX, false)); /* blind: the 60 s give-back restarts */
    for (u32 i = 0; i < 59; i++)
        CHECK(fan_hyb_step(&g, t += 1000, 70000, false));
    CHECK(fan_hyb_step(&g, t += 1000, 70000, false));
    CHECK(!fan_hyb_step(&g, t += 1000, 70000, false)); /* 60 s of valid samples: hands back */
}

TEST(the_park_hook_ends_the_early_override_for_good)
{
    rig(true);
    run_ms(2500, 89000, false);
    CHECK_EQ(kk("F0md")->val, 1u);
    fanctl_release(&F);
    run_ms(2500, 89000, false);
    CHECK_EQ(kk("F0md")->val, 0u);
    CHECK_EQ(kk("F1md")->val, 0u);
    u32 w = kk("F0md")->wr + kk("F0Tg")->wr;
    run_ms(30000, 120000, true); /* an EMERG-hot machine does not take them back */
    CHECK_EQ(kk("F0md")->wr + kk("F0Tg")->wr, w);
}
