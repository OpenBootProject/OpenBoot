// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* GPUFLOOR (RE-ANSWER-NATIVEPERF-Q3.md K1 / K4 / K6 / K7 / K8): the run-time floor word, the FA override block and its write order, the live idle-off decision,
 * and the glue functions of core/agx_gpu.c over scripted power / config / region blocks. */
#include <string.h>
#include "agx_test.h"
#include "fake_os.h"
#include "agx_gpu.h"
#include "agx_knob.h"

static fake_os f;
static struct agx_gpu g;
static uint8_t pbuf[0x12728 + 64] __attribute__((aligned(64)));
static uint8_t cbuf[0x2000] __attribute__((aligned(64)));
static uint8_t t2buf[0x1000] __attribute__((aligned(64)));
static unsigned cleans_seen, reload_seen_at;
static size_t min_clean_bytes; /* GPUFLOOR-REVIEW: the smallest region sync; it must reach the last payload word +0x6d0..+0x6d3 */
static int fw_clears; /* 1 = a "firmware" that clears the reload word on the clean after it was set */

static uint32_t rd(const uint8_t *b, uint32_t o) { return agx_dvfs_get32(b, o); }

static void on_clean(fake_os *ff, const void *va, size_t bytes)
{
    (void)ff;
    if ((const uint8_t *)va == t2buf + AGX_GF_R_LINE) {
        cleans_seen++;
        if (min_clean_bytes == 0 || bytes < min_clean_bytes)
            min_clean_bytes = bytes;
        if (rd(t2buf, AGX_GF_R_FA_RELOAD) != 0 && reload_seen_at == 0)
            reload_seen_at = cleans_seen; /* the clean index at which the reload word was first visible */
        if (fw_clears && cleans_seen == 3)
            agx_dvfs_put32(t2buf, AGX_GF_R_FA_RELOAD, 0); /* GFX1 consumed it */
    }
}

static void setup(void)
{
    fake_os_init(&f);
    f.on_clean = on_clean;
    memset(&g, 0, sizeof g);
    g.dev.os = &f.os;
    g.fw.res[AGX_FWRES_T1].va = pbuf;
    g.fw.t1_off[AGX_FWINIT_T1_HW] = 0;
    g.fw.res[AGX_FWRES_CFG].va = cbuf;
    g.fw.res[AGX_FWRES_T2].va = t2buf;
    g.fw.t2_off[14] = 0;
    g.fw.params.pwr.max_state = 13;
    memset(pbuf, 0, sizeof pbuf);
    memset(cbuf, 0, sizeof cbuf);
    memset(t2buf, 0, sizeof t2buf);
    cleans_seen = reload_seen_at = 0;
    min_clean_bytes = 0;
    fw_clears = 0;
}

TEST(floor_word_is_state_times_100_clamped)
{
    CHECK_EQ(agx_gf_floor_word(0, 13), 0);
    CHECK_EQ(agx_gf_floor_word(1, 13), 100);
    CHECK_EQ(agx_gf_floor_word(7, 13), 700);
    CHECK_EQ(agx_gf_floor_word(13, 13), 1300);
    CHECK_EQ(agx_gf_floor_word(14, 13), 1300);
    CHECK_EQ(agx_gf_floor_word(99, 13), 1300);
    CHECK_EQ(agx_gf_floor_word(5, 0), 500); /* no top known: 13 */
    CHECK_EQ(agx_gf_floor_word(9, 8), 800);
}

TEST(idle_off_comes_from_the_live_word_only_when_asked)
{
    CHECK_EQ(agx_gf_idle_from_live(0, 0, 1, 1), 0); /* knob off: the boot word, whatever the live word */
    CHECK_EQ(agx_gf_idle_from_live(0, 1, 1, 0), 1);
    CHECK_EQ(agx_gf_idle_from_live(1, 0, 1, 1), 1); /* ATTACH to a firmware with idle-off the word did not know */
    CHECK_EQ(agx_gf_idle_from_live(1, 1, 1, 0), 0); /* the word says idle-off, the firmware never powers off */
    CHECK_EQ(agx_gf_idle_from_live(1, 1, 0, 0), 1); /* no config block: the word */
}

TEST(regs_ok_decision_table)
{
    CHECK_EQ(agx_gf_regs_ok(0, 1, 0), 1); /* no idle-off: always */
    CHECK_EQ(agx_gf_regs_ok(0, 0, 0), 1);
    CHECK_EQ(agx_gf_regs_ok(1, 1, 0), 0); /* GPU off: never a G-window read */
    CHECK_EQ(agx_gf_regs_ok(1, 1, 7), 1);
    CHECK_EQ(agx_gf_regs_ok(1, 0, 7), 0); /* no power block */
}

TEST(live_sync_is_inert_without_the_knob_and_follows_cfg30_with_it)
{
    uint32_t live = 99;
    _Bool mm;

    setup();
    g.fw.params.pwr_idle_off = 0;
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_PWRMGT, 1);
    CHECK_EQ(agx_gpu_idle_live_sync(&g, &live, &mm), 0); /* idle_live clear: nothing read, nothing changed */
    CHECK_EQ(g.fw.params.pwr_idle_off, 0);
    g.idle_live = 1;
    CHECK_EQ(agx_gpu_idle_live_sync(&g, &live, &mm), 1);
    CHECK_EQ(live, 1);
    CHECK_EQ(g.fw.params.pwr_idle_off, 1);
    CHECK_EQ(mm, 1);
    CHECK_EQ(agx_gpu_regs_ok(&g), 0); /* PB+0x38 == 0: no register read */
    agx_dvfs_put32(pbuf, AGX_DVFS_PB_CUR, 5);
    CHECK_EQ(agx_gpu_regs_ok(&g), 1);
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_PWRMGT, 0); /* the firmware never powers off */
    CHECK_EQ(agx_gpu_idle_live_sync(&g, &live, &mm), 1);
    CHECK_EQ(g.fw.params.pwr_idle_off, 0);
    CHECK_EQ(mm, 1);
    CHECK_EQ(agx_gpu_idle_live_sync(&g, &live, &mm), 1);
    CHECK_EQ(mm, 0); /* agrees now */
    g.fw.res[AGX_FWRES_CFG].va = NULL;
    CHECK_EQ(agx_gpu_idle_live_sync(&g, &live, &mm), 0);
}

TEST(floor_rt_writes_cfg_ec_only_and_returns_the_before_words)
{
    uint32_t b[2];

    setup();
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_DL_EFFORT, 0x1234);
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_CAP, 1300);
    CHECK_EQ(agx_gpu_perf_floor_rt(&g, 7, b), 700);
    CHECK_EQ(rd(cbuf, AGX_DVFS_CFG_DL_XFER), 700);
    CHECK_EQ(b[0], 0x1234);
    CHECK_EQ(b[1], 0);
    CHECK_EQ(rd(cbuf, AGX_DVFS_CFG_DL_EFFORT), 0x1234); /* the effort word is not touched */
    CHECK_EQ(rd(cbuf, AGX_DVFS_CFG_CAP), 1300);
    CHECK_EQ(agx_gpu_perf_floor_rt(&g, 99, b), 1300);
    CHECK_EQ(b[1], 700);
    CHECK_EQ(agx_gpu_perf_floor_rt(&g, 0, b), 0);
    CHECK_EQ(rd(cbuf, AGX_DVFS_CFG_DL_XFER), 0);
    g.fw.res[AGX_FWRES_CFG].va = NULL;
    CHECK_EQ(agx_gpu_perf_floor_rt(&g, 3, b), 0xffffffffu);
}

TEST(fa_block_offsets_values_and_zero_means_default)
{
    uint8_t r[0x700];
    struct agx_gf_fa fa = {0, 0, 0};

    memset(r, 0, sizeof r);
    CHECK_EQ(agx_gf_fa_active(&fa), 0);
    agx_gf_fa_fill(r, &fa, 13);
    CHECK_EQ(rd(r, 0x6a4), 1);
    CHECK_EQ(rd(r, 0x6ac), 0);
    CHECK_EQ(rd(r, 0x6b0), 0);               /* 0 = the firmware's 10 % */
    CHECK_EQ(rd(r, 0x6b4), 8000);
    CHECK_EQ(rd(r, 0x6bc), 4000);
    CHECK_EQ(rd(r, 0x6c4), 2000);
    CHECK_EQ(rd(r, 0x6cc), 1000);
    CHECK_EQ(rd(r, 0x6b8), 300);
    CHECK_EQ(rd(r, 0x6c0), 300);
    CHECK_EQ(rd(r, 0x6c8), 300);
    CHECK_EQ(rd(r, 0x6d0), 400);
    CHECK_EQ(rd(r, 0x6a0), 0);               /* the fill never writes the reload word */
    fa = (struct agx_gf_fa){50, 1000, 13};
    CHECK_EQ(agx_gf_fa_active(&fa), 1);
    agx_gf_fa_fill(r, &fa, 13);
    CHECK_EQ(rd(r, 0x6b0), 50);
    CHECK_EQ(rd(r, 0x6ac), 1300);
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(rd(r, 0x6b4 + 8 * i), 1000);
    fa = (struct agx_gf_fa){200, 99999, 99};   /* out of range clamps */
    agx_gf_fa_fill(r, &fa, 13);
    CHECK_EQ(rd(r, 0x6b0), 90);
    CHECK_EQ(rd(r, 0x6b4), 8000);            /* GPUFLOOR-REVIEW: the captured range 1000..8000 us */
    CHECK_EQ(rd(r, 0x6ac), 1300);
    fa = (struct agx_gf_fa){0, 1, 0};
    agx_gf_fa_fill(r, &fa, 13);
    for (unsigned i = 0; i < 4; i++)
        CHECK_EQ(rd(r, 0x6b4 + 8 * i), 1000);
}

TEST(region_writer_orders_payload_before_reload_and_a_stale_write_back_never_re_raises_it)
{
    setup();
    fw_clears = 1;
    g.fa_idle_tol = 40;
    g.fa_timer_us = 1000;
    CHECK_EQ(agx_gpu_fa_override(&g), 1);
    CHECK_EQ(cleans_seen, 3);            /* drop, payload, reload: three cleans of the block */
    CHECK(min_clean_bytes >= AGX_GF_R_FA_STEP(3) + 4u - AGX_GF_R_LINE); /* GPUFLOOR-REVIEW: every sync reaches +0x6d3 (the block crosses into line +0x6c0) */
    CHECK_EQ(reload_seen_at, 3);         /* the reload word first became visible at the LAST clean, never before the payload's clean */
    CHECK_EQ(rd(t2buf, 0x6b0), 40);
    CHECK_EQ(rd(t2buf, 0x6b4), 1000);
    CHECK_EQ(rd(t2buf, 0x6a0), 0);       /* the "firmware" consumed it; nothing of ours writes it again */
    CHECK_EQ(g.fa_applied, 1);
}

TEST(fa_override_all_zero_does_nothing_until_a_block_was_written_then_restores_defaults)
{
    setup();
    CHECK_EQ(agx_gpu_fa_override(&g), 2);
    CHECK_EQ(cleans_seen, 0);
    CHECK_EQ(rd(t2buf, 0x6a0), 0);
    g.fa_idle_tol = 60;
    CHECK_EQ(agx_gpu_fa_override(&g), 1);
    CHECK_EQ(g.fa_applied, 1);
    g.fa_idle_tol = 0;
    CHECK_EQ(agx_gpu_fa_override(&g), 1);  /* back at 0: the defaults are written back */
    CHECK_EQ(rd(t2buf, 0x6b0), 0);
    CHECK_EQ(rd(t2buf, 0x6b4), 8000);
    CHECK_EQ(g.fa_applied, 0);
    CHECK_EQ(agx_gpu_fa_override(&g), 2);
    g.fw.res[AGX_FWRES_T2].va = NULL;
    g.fa_idle_tol = 5;
    CHECK_EQ(agx_gpu_fa_override(&g), 0);
}

TEST(probe_reads_the_p_state_and_the_requester_9_and_fa_words)
{
    struct agx_gf_probe p;

    setup();
    agx_dvfs_put32(pbuf, AGX_DVFS_PB_CUR, 9);
    agx_dvfs_put32(pbuf, AGX_DVFS_PB_FLOOR, 700);
    agx_dvfs_put32(pbuf, AGX_DVFS_PB_FLOOR_FIX, 700);
    agx_dvfs_put32(pbuf, AGX_DVFS_PB_DL_MHZ, 1620);
    agx_dvfs_put32(pbuf, AGX_DVFS_PB_FA_DEMAND, 0x04030201); /* an unaligned word that crosses the 0xc80 line */
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_DL_XFER, 700);
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_PWRMGT, 1);
    agx_dvfs_put32(cbuf, AGX_DVFS_CFG_CAP, 1300);
    t2buf[0x680] = 1;
    CHECK_EQ(agx_gpu_floor_probe(&g, &p), 1);
    CHECK_EQ(p.pb38, 9);
    CHECK_EQ(p.pb22cc, 700);
    CHECK_EQ(p.pb22d0, 700);
    CHECK_EQ(p.pb22b8, 1620);
    CHECK_EQ(p.pb_fa_dem, 0x04030201);
    CHECK_EQ(p.cfg_ec, 700);
    CHECK_EQ(p.cfg_30, 1);
    CHECK_EQ(p.cfg_9c, 1300);
    CHECK_EQ(p.r680, 1);
    g.fw.res[AGX_FWRES_T2].va = NULL;
    CHECK_EQ(agx_gpu_floor_probe(&g, &p), 0);
}

TEST(runtime_knobs_have_names_and_ranges)
{
    CHECK_EQ(agx_knob_find("PerfFloorRt", 32), AGX_KNOB_PERF_FLOOR_RT);
    CHECK_EQ(agx_knob_check(AGX_KNOB_PERF_FLOOR_RT, 13), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_PERF_FLOOR_RT, 14), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_FA_IDLE_TOL, 90), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_FA_IDLE_TOL, 91), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_FA_TIMER_US, 8000), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_check(AGX_KNOB_FA_TIMER_US, 8001), AGX_KNOB_RANGE);
    CHECK_EQ(agx_knob_check(AGX_KNOB_FA_FIXED, 13), AGX_KNOB_OK);
    CHECK_EQ(agx_knob_find("IdleOffLive", 32), -1); /* StartDevice only */
}
