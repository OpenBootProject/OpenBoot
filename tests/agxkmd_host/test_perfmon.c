// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PERF.md section 10: the pure perf read-out helpers (core/agx_perfmon.c): word decode, job histogram / line rule, thermal back-off step. */
#include <stdint.h>
#include <string.h>
#include "agx_test.h"
#include "agx_perfmon.h"
#include "agx_dvfs.h"

static uint8_t pb[0x12800], cfg[0x1000];

TEST(perfmon_read_decodes_the_power_block_words) {
    struct agx_perf_sample s;

    memset(pb, 0, sizeof pb);
    memset(cfg, 0, sizeof cfg);
    agx_dvfs_put32(pb, AGX_DVFS_PB_CUR, 13);
    agx_dvfs_put32(pb, AGX_DVFS_PB_TARGET, 1300);
    agx_dvfs_put32(pb, AGX_DVFS_PB_LIMITER, 0);
    agx_dvfs_put32(pb, AGX_DVFS_PB_UTIL_IN, 100);
    agx_dvfs_put32(pb, AGX_DVFS_PB_UTIL_FILT, 0x42bd147bu); /* 94.54 (du-u2) */
    agx_dvfs_put32(pb, AGX_DVFS_PB_UTIL_OUT, 0x42be0000u);  /* 95.0 */
    agx_dvfs_put32(pb, AGX_DVFS_PB_FLOOR, 400);
    agx_dvfs_put32(cfg, AGX_DVFS_CFG_CAP, 1300);
    agx_perfmon_read(pb, cfg, &s);
    CHECK_EQ(s.cur, 13u);
    CHECK_EQ(s.target, 1300u);
    CHECK_EQ(s.util_in, 100u);
    CHECK_EQ(s.util_filt_c, 9454u);
    CHECK_EQ(s.util_out_c, 9500u);
    CHECK_EQ(s.floor, 400u);
    CHECK_EQ(s.cap, 1300u);
    CHECK_EQ(s.hw_state, AGX_PERFMON_NA);
    agx_perfmon_read(pb, NULL, &s);
    CHECK_EQ(s.cap, AGX_PERFMON_NA);
    CHECK_EQ(agx_perfmon_f32_c(0x42940000u), 7400u); /* 74.0, U0 filt */
    CHECK_EQ(agx_perfmon_f32_c(0xbf800000u), 0u);    /* negative */
    CHECK_EQ(agx_perfmon_f32_c(0x7fc00000u), 0u);    /* NaN */
    CHECK_EQ(agx_perfmon_f32_c(0u), 0u);
}

TEST(perfmon_add_counts_states_and_prints_on_change_and_every_256th) {
    struct agx_perfmon m;
    struct agx_perf_sample s;
    int lines = 0;

    memset(&m, 0, sizeof m);
    memset(&s, 0, sizeof s);
    s.cur = 1;
    for (unsigned i = 0; i < 300; i++)
        lines += agx_perfmon_add(&m, &s); /* job 0 and job 256 */
    CHECK_EQ(lines, 2);
    s.cur = 10;
    CHECK_EQ(agx_perfmon_add(&m, &s), 1);
    CHECK_EQ(agx_perfmon_add(&m, &s), 0);
    CHECK_EQ(m.jobs[1], 300u);
    CHECK_EQ(m.jobs[10], 2u);
    CHECK_EQ(m.max_cur, 10u);
    m.lines = AGX_PERFMON_LINES;
    s.cur = 4;
    CHECK_EQ(agx_perfmon_add(&m, &s), 0); /* capped */
    CHECK_EQ(m.jobs[4], 1u);
}

TEST(perfmon_tcap_steps_down_at_the_limit_and_up_below_the_hysteresis) {
    CHECK_EQ(agx_perfmon_tcap_step(13, 13, 950, 95), 12u);  /* at the limit: one down */
    CHECK_EQ(agx_perfmon_tcap_step(4, 13, 1000, 95), 4u);   /* never below the minimum */
    CHECK_EQ(agx_perfmon_tcap_step(10, 13, 930, 95), 10u);  /* inside the band: hold */
    CHECK_EQ(agx_perfmon_tcap_step(10, 13, 920, 95), 11u);  /* 3 C below: one up */
    CHECK_EQ(agx_perfmon_tcap_step(13, 13, 500, 95), 13u);  /* never above the top */
    CHECK_EQ(agx_perfmon_tcap_step(0, 13, 500, 95), 13u);   /* no cap yet = top */
    CHECK_EQ(agx_perfmon_tcap_step(9, 13, 0, 95), 9u);      /* no temperature: no change */
    CHECK_EQ(agx_perfmon_tcap_step(2, 3, 990, 95), 2u);     /* hot never raises a cap that is already below the minimum */
}

TEST(fwutil_fill_writes_the_kext_tunables_and_nothing_around_them) {
    /* PERF.md section 12.5: AGX..AcceleratorX::populateFwUtilPerfTunables kext into cfg+0x9e8 (initPowerAndPerformanceData kext) */
    static const uint8_t want[32] = {1, 0, 0, 0, 0, 2, 2, 1, 1, 0x28, 10, 1, 1, 1, 2, 0x28, 10, 1, 1, 1, 2, 0x28, 10, 1, 1, 1, 1, 0x28, 10, 1, 1, 0};

    memset(cfg, 0xee, sizeof cfg);
    agx_dvfs_fill_fwutil(cfg);
    CHECK(memcmp(cfg + 0x9e8, want, sizeof want) == 0);
    CHECK_EQ(cfg[0x9e7], 0xee);
    CHECK_EQ(cfg[0xa08], 0xee);
    CHECK_EQ(agx_dvfs_get32(cfg, AGX_DVFS_CFG_FWUTIL), 1u); /* GFX1 F1:0x1db88:60 copies this u32 to PB+0x11a23 (the enable) */
    CHECK_EQ(cfg[0x9ed], 2);                                /* first-enable level (F1:0x1dd08:34 -> PB+0x11a28) */
    CHECK_EQ(cfg[0x9ef + 6 * 2 + 2], 0x28);                 /* level 2 up threshold 40 % (F1:0x1dd08:94) */
}
