// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of win/gpu/agxkmd/core/agx_dvfs.h: the state clamp, the config caps of step bit 2048, the kick guard that refuses the
 * hwq4-7c combination (quantum set, perf cap 0), the lowest cap, the init floor and the run-time cap of `agxfw dvfs 1 p`. */
#include <stdint.h>
#include <string.h>
#include "agx_test.h"
#include "agx_dvfs.h"

TEST(clamp_keeps_requests_between_base_and_top) {
    CHECK_EQ(agx_dvfs_clamp(0, 1, 13), 1);
    CHECK_EQ(agx_dvfs_clamp(1, 1, 13), 1);
    CHECK_EQ(agx_dvfs_clamp(7, 1, 13), 7);
    CHECK_EQ(agx_dvfs_clamp(13, 1, 13), 13);
    CHECK_EQ(agx_dvfs_clamp(14, 1, 13), 13);
    CHECK_EQ(agx_dvfs_clamp(0xffffffffu, 1, 13), 13);
    CHECK_EQ(agx_dvfs_clamp(2, 3, 13), 3);  /* never below the base state */
    CHECK_EQ(agx_dvfs_clamp(5, 0, 13), 5);  /* base 0 is read as 1: state 0 is "off" */
    CHECK_EQ(agx_dvfs_clamp(0, 0, 13), 1);
    CHECK_EQ(agx_dvfs_clamp(9, 4, 2), 4);   /* a top below the base collapses to the base */
}

TEST(config_caps_are_the_kext_values_for_13_states) {
    static uint8_t cfg[0x1ca0];

    memset(cfg, 0xa5, sizeof cfg);
    CHECK_EQ(agx_dvfs_fill_cfg(cfg, 13), 0);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c), 1300); /* fw+0xf1c * 100, kext L2744 */
    CHECK_EQ(agx_dvfs_get32(cfg, 0x7f0), 1);   /* L2745 */
    CHECK_EQ(agx_dvfs_get32(cfg, 0x7f4), 1);   /* L2746 */
    CHECK_EQ(agx_dvfs_get32(cfg, 0x90), 1300);
    CHECK_EQ(agx_dvfs_get32(cfg, 0xa4), 0);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x98), 0xa5a5a5a5u); /* neighbours untouched */
    CHECK_EQ(agx_dvfs_get32(cfg, 0xa0), 0xa5a5a5a5u);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x7f8), 0xa5a5a5a5u);
    CHECK_EQ(agx_dvfs_fill_cfg(cfg, 0), -1);
    CHECK_EQ(agx_dvfs_fill_cfg(cfg, 16), -1);
}

TEST(kick_guard_refuses_the_hwq4_7c_combination) {
    /* boot 1870 (78+256+512+1024): quantum 0x186a, config+0x9c never written */
    CHECK_EQ(agx_dvfs_kick_check(0x186a, 0, 0, 100), AGX_DVFS_NO_CAP);
    /* no quantum: the off phase needs a window rollover, so D0's mode 2 / target 0 is harmless */
    CHECK_EQ(agx_dvfs_kick_check(0, 0, 2, 0), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check(0x186a, 1300, 0, 100), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check(0x186a, 1300, 2, 100), AGX_DVFS_DUTY);
    CHECK_EQ(agx_dvfs_kick_check(0x186a, 1300, 0, 99), AGX_DVFS_LOW_TARGET);
    CHECK_EQ(agx_dvfs_kick_check(0x186a, 99, 0, 1300), AGX_DVFS_NO_CAP);
    CHECK_EQ(agx_dvfs_kick_check(0, 1300, 1, 100), AGX_DVFS_BAD_MODE); /* F1:0x1446c aborts on any mode but 0 / 2 */
    CHECK(strncmp(agx_dvfs_check_name(AGX_DVFS_OK), "SAFE", 4) == 0);
    CHECK(strncmp(agx_dvfs_check_name(AGX_DVFS_DUTY), "UNSAFE", 6) == 0);
}

TEST(min_cap_is_the_lowest_of_config_and_power_block_caps) {
    static uint8_t pb[0x12728], cfg[0x1ca0];

    memset(pb, 0, sizeof pb);
    memset(cfg, 0, sizeof cfg);
    CHECK_EQ(agx_dvfs_min_cap(pb, cfg), 0);
    CHECK_EQ(agx_dvfs_fill_cfg(cfg, 13), 0);
    CHECK_EQ(agx_dvfs_min_cap(pb, cfg), 0); /* model caps still 0: what boot +1024+2048 without +0x100000 would have */
    CHECK_EQ(agx_dvfs_fill_nolimit(pb, 13), 0);
    CHECK_EQ(agx_dvfs_get32(pb, 0x4618), 1300);
    CHECK_EQ(agx_dvfs_get32(pb, 0x23d4), 1300);
    CHECK_EQ(agx_dvfs_get32(pb, 0xb04), 1300);
    CHECK_EQ(agx_dvfs_min_cap(pb, cfg), 0); /* +0x4124 / +0x4864 / +0x49d0 come from the 512 / 1024 fills */
    agx_dvfs_put32(pb, 0x4124, 1300);
    agx_dvfs_put32(pb, 0x4864, 1300);
    agx_dvfs_put32(pb, 0x49d0, 1300);
    CHECK_EQ(agx_dvfs_min_cap(pb, cfg), 1300);
    agx_dvfs_put32(cfg, 0x90, 700);
    CHECK_EQ(agx_dvfs_min_cap(pb, cfg), 700);
}

TEST(floor_and_runtime_cap_are_clamped_to_base_and_top) {
    static uint8_t pb[0x12728], cfg[0x1ca0];

    memset(pb, 0x11, sizeof pb);
    CHECK_EQ(agx_dvfs_fill_floor(pb, 20, 1, 13), 13);
    CHECK_EQ(agx_dvfs_get32(pb, 0x22cc), 1300);
    CHECK_EQ(agx_dvfs_get32(pb, 0x22d0), 1300);
    CHECK_EQ(agx_dvfs_get32(pb, 0x22c8), 0x11111111u);
    CHECK_EQ(agx_dvfs_get32(pb, 0x22d4), 0x11111111u);
    CHECK_EQ(agx_dvfs_fill_floor(pb, 0, 1, 13), 1);
    CHECK_EQ(agx_dvfs_get32(pb, 0x22d0), 100);
    memset(cfg, 0, sizeof cfg);
    CHECK_EQ(agx_dvfs_set_cap(cfg, 0, 1, 13), 1); /* never a cap below one state: cap 0 is the duty-cycle trigger */
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c), 100);
    CHECK_EQ(agx_dvfs_set_cap(cfg, 99, 1, 13), 13);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c), 1300);
    CHECK_EQ(agx_dvfs_set_cap(cfg, 7, 1, 13), 7);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c), 700);
}

TEST(guard3_refuses_every_configuration_that_failed_on_hardware) {
    const uint32_t F = AGX_DVFS_FORCE_WORD;

    /* no quantum: D0-D2, E0, E1 all passed; the tick is not measured */
    CHECK_EQ(agx_dvfs_kick_check3(0, 0, 2, 0, -1, 0), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check3(0, 1300, 0, 100, -1, 0), AGX_DVFS_OK);
    /* hwq4-7c freeze class: refused with or without the force word */
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 0, 0, 100, 1, F), AGX_DVFS_NO_CAP);
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 1300, 2, 100, 1, F), AGX_DVFS_DUTY);
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 1300, 0, 0, 1, F), AGX_DVFS_LOW_TARGET);
    /* lq5-e2 (boot 1052494: caps >= 100, mode 0, target 100): timed out, so only with the force word */
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 100, 0, 100, 1, 0), AGX_DVFS_TIMEOUT_CLASS);
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 100, 0, 100, -1, 0x464f5242u), AGX_DVFS_TIMEOUT_CLASS);
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 100, 0, 100, 1, F), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 100, 0, 100, -1, F), AGX_DVFS_OK);
    /* the tick clock did not move: refused even when forced */
    CHECK_EQ(agx_dvfs_kick_check3(0x186a, 1300, 0, 100, 0, F), AGX_DVFS_TICK_STOPPED);
    CHECK(strncmp(agx_dvfs_check3_name(AGX_DVFS_TIMEOUT_CLASS), "UNSAFE", 6) == 0);
    CHECK(strncmp(agx_dvfs_check3_name(AGX_DVFS_TICK_STOPPED), "UNSAFE", 6) == 0);
    CHECK(strncmp(agx_dvfs_check3_name(AGX_DVFS_OK), "SAFE", 4) == 0);
}

TEST(tick_clock_needs_two_quanta_to_call_it_stopped) {
    CHECK_EQ(agx_dvfs_tick_moved(5, 5, 0x186a, 48000), 0);  /* 2 ms at 24 MHz, quantum 260 us: must have moved */
    CHECK_EQ(agx_dvfs_tick_moved(5, 9, 0x186a, 48000), 1);
    CHECK_EQ(agx_dvfs_tick_moved(5, 5, 0x186a, 0x186a), -1); /* waited one quantum only: undecided */
    CHECK_EQ(agx_dvfs_tick_moved(5, 5, 0, 480000), -1);      /* no quantum: no period to expect */
    CHECK_EQ(agx_dvfs_tick_moved(5, 6, 0, 480000), 1);
}

TEST(power_block_tick_and_fa_offsets_match_the_firmware) {
    static uint8_t pb[0x12728];

    CHECK_EQ(AGX_DVFS_PB_T_LAST, 0x12188u);  /* F1:0x2bb74:512 */
    CHECK_EQ(AGX_DVFS_PB_T_NEXT, 0x12190u);  /* F1:0x2bb74:1685, F1:0x1446c:95 */
    CHECK_EQ(AGX_DVFS_PB_RES + 4 * 13, 0x25cu);
    CHECK_EQ(AGX_DVFS_PB_FA_TIMER(0), 0xc01u); /* F1:0x11eb4: timer = PB+0xc01 + stage * 8 */
    CHECK_EQ(AGX_DVFS_PB_FA_TIMER(3), 0xc19u);
    /* the FA words as our fill writes them (power-block-fields.tsv rows 0xbf4..0xc14, macOS values): u64 stores, read back unaligned */
    memset(pb, 0, sizeof pb);
    agx_dvfs_put32(pb, 0xbf4, 0x401);
    agx_dvfs_put32(pb, 0xbf8, 0x6400);
    agx_dvfs_put32(pb, 0xbfc, 0xa00);
    agx_dvfs_put32(pb, 0xc00, 0x1f4000);
    agx_dvfs_put32(pb, 0xc04, 0x12c00);
    agx_dvfs_put32(pb, 0xc08, 0xfa000);
    agx_dvfs_put32(pb, 0xc0c, 0x12c00);
    agx_dvfs_put32(pb, 0xc10, 0x7d000);
    agx_dvfs_put32(pb, 0xc14, 0x12c00);
    agx_dvfs_put32(pb, 0xc18, 0x3e800);
    CHECK_EQ(pb[AGX_DVFS_PB_FA_EN], 1);
    CHECK_EQ(pb[AGX_DVFS_PB_FA_N], 4);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_START), 100);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(0)), 8000);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(1)), 4000);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(2)), 2000);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_TIMER(3)), 1000);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STEP(0)), 10);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STEP(1)), 300);
    CHECK_EQ(agx_dvfs_get32(pb, AGX_DVFS_PB_FA_STEP(3)), 300);
    CHECK_EQ(agx_dvfs_get64(pb, 0xc08), 0x00012c00000fa000ull);
}

TEST(idle_off_fill_writes_the_four_config_words) {
    static uint8_t cfg[0x1ca0];

    memset(cfg, 0xa5, sizeof cfg);
    CHECK_EQ(agx_dvfs_fill_idle_off(cfg, AGX_DVFS_IDLE_OFF_MS_DEF, AGX_DVFS_FENDER_OFF_MS_DEF, AGX_DVFS_EARLY_WAKE_MS_DEF), 0);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x30), 1);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c0), 2);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c4), 40);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c8), 5);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x34), 0xa5a5a5a5u); /* smart idle-off untouched */
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9cc), 0xa5a5a5a5u);
    memset(cfg, 0, sizeof cfg);
    CHECK_EQ(agx_dvfs_fill_idle_off(cfg, 1001, 40, 5), -1);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x30), 0); /* refused: nothing written */
}

TEST(state_trace_keeps_transitions_and_reads_the_macos_ladder) {
    struct agx_pwrtr tr;

    agx_pwrtr_init(&tr);
    /* off at the kick, then P1 8.5 ms, P4 4.2, P7 2.1, P10 1.3, P13 (macos-perf-report.md), in us */
    CHECK_EQ(agx_pwrtr_add(&tr, 0, 0), 1);
    CHECK_EQ(agx_pwrtr_add(&tr, 50, 0), 0);
    CHECK_EQ(agx_pwrtr_add(&tr, 1400, 1), 1);
    CHECK_EQ(agx_pwrtr_add(&tr, 9900, 4), 1);
    CHECK_EQ(agx_pwrtr_add(&tr, 14100, 7), 1);
    CHECK_EQ(agx_pwrtr_add(&tr, 16200, 10), 1);
    CHECK_EQ(agx_pwrtr_add(&tr, 17500, 13), 1);
    CHECK_EQ(tr.n, 6);
    CHECK_EQ(agx_pwrtr_dwell(&tr, 1, 30000), 8500);
    CHECK_EQ(agx_pwrtr_dwell(&tr, 4, 30000), 1300);
    CHECK_EQ(agx_pwrtr_dwell(&tr, 5, 30000), 12500);
    CHECK_EQ(agx_pwrtr_dwell(&tr, 6, 30000), 0);
    CHECK_EQ(agx_pwrtr_ladder(&tr), 5);
    /* our today: always on at state 1 */
    agx_pwrtr_init(&tr);
    (void)agx_pwrtr_add(&tr, 0, 1);
    CHECK_EQ(agx_pwrtr_ladder(&tr), 1);
    agx_pwrtr_init(&tr);
    (void)agx_pwrtr_add(&tr, 0, 13);
    CHECK_EQ(agx_pwrtr_ladder(&tr), 0);
    /* overflow is counted, not stored */
    agx_pwrtr_init(&tr);
    for (uint32_t i = 0; i < AGX_PWRTR_MAX + 3; i++)
        (void)agx_pwrtr_add(&tr, i, i & 1);
    CHECK_EQ(tr.n, AGX_PWRTR_MAX);
    CHECK_EQ(tr.dropped, 3);
}

TEST(idle_off_offsets_match_the_firmware_reads) {
    CHECK_EQ(AGX_DVFS_CFG_PWRMGT / 4, 0xcu);        /* F1:0x2fc8: 0x102310 = cfg[0xc] */
    CHECK_EQ(AGX_DVFS_CFG_SMART_IDLE / 4, 0xdu);    /* 0x102314 = cfg[0xd] */
    CHECK_EQ(AGX_DVFS_CFG_IDLE_OFF_MS / 4, 0x270u); /* 0x102390 = cfg[0x270] */
    CHECK_EQ(AGX_DVFS_CFG_FENDER_OFF_MS / 4, 0x271u); /* role 0 F:0x306c: 0x109354 = cfg[0x271] */
    CHECK_EQ(AGX_DVFS_CFG_EARLY_WAKE_MS / 4, 0x272u); /* 0x102398 = cfg[0x272] */
}

/* quantum-freeze-report.md: the GFX1 crashlog of hardware run lq5-e2 (quantum set), words as the host logged them */
static void put32(uint8_t *b, uint32_t off, uint32_t v)
{
    agx_dvfs_put32(b, off, v);
}

TEST(crash_decode_reads_the_lq5_e2_gfx1_abort) {
    static uint8_t cl[0x9c0];
    struct agx_dvfs_crash o;

    memset(cl, 0xef, sizeof cl);
    CHECK_EQ(agx_dvfs_crash_decode(cl, sizeof cl, &o), 0); /* the buffer's fill: not crashed */
    memset(cl, 0, sizeof cl);
    put32(cl, 0x000, 0x434c4845); put32(cl, 0x004, 0x303); put32(cl, 0x008, 0x9c0); put32(cl, 0x00c, 0x804);
    put32(cl, 0x020, 0x43766572); put32(cl, 0x028, 0x300); put32(cl, 0x02c, 0x80);   /* Cver */
    put32(cl, 0x0a0, 0x4374696d); put32(cl, 0x0a8, 0x100); put32(cl, 0x0ac, 0x20);   /* Ctim */
    put32(cl, 0x0c0, 0x43726738); put32(cl, 0x0c8, 0x401); put32(cl, 0x0cc, 0x360);  /* Crg8 */
    put32(cl, 0x0d8, 0x64); put32(cl, 0x0e0, 0x4000001a); put32(cl, 0x100, 0xffffffff);
    put32(cl, 0x120, 0x001030ec); put32(cl, 0x124, 0xfffffc00); put32(cl, 0x128, 0xffffffff);
    put32(cl, 0x1c8, 0x0001ab40); put32(cl, 0x1cc, 0x63d03000); put32(cl, 0x1d0, 0x0007ba70); put32(cl, 0x1d4, 0xfffffc00);
    put32(cl, 0x1d8, 0x0001a9c8); put32(cl, 0x1dc, 0xfffffc00); put32(cl, 0x400, 0x001030e8); put32(cl, 0x404, 0xfffffc04);
    put32(cl, 0x408, 0xffffffff); put32(cl, 0x40c, 0xffffffff); put32(cl, 0x410, 0x96000006);
    put32(cl, 0x420, 0x43637374); put32(cl, 0x42c, 0x60);                            /* Ccst */
    CHECK_EQ(agx_dvfs_crash_decode(cl, sizeof cl, &o), 1);
    CHECK(o.pc == AGX_DVFS_F1_PC_AFR_LIM);
    CHECK(o.far_addr == 0xfffffc04001030e8ull); /* F1 0x1030ec + 4 * 0xffffffff */
    CHECK_EQ(o.esr, 0x96000006u);          /* data abort, same EL, translation fault level 2 */
    CHECK(o.x8 == 0);                      /* PB+0x78 */
    CHECK(o.x9 == 0xfffffc00001030ecull);  /* the domain-1 table */
    CHECK(o.x10 == 0xffffffffull);         /* PB+0x78 - 1 */
    CHECK(o.sp == 0xfffffc000007ba70ull);
    CHECK(o.lr == 0x63d030000001ab40ull);
    put32(cl, 0x0cc, 0x100);               /* a register section too short to hold the ESR */
    CHECK_EQ(agx_dvfs_crash_decode(cl, sizeof cl, &o), -1);
    CHECK_EQ(agx_dvfs_crash_decode(cl, 0x10, &o), 0);
}

TEST(afr_limiter_off_clears_only_config_0x7f4_and_the_crash_class) {
    static uint8_t cfg[0x1ca0];

    memset(cfg, 0, sizeof cfg);
    CHECK_EQ(agx_dvfs_fill_cfg(cfg, 13), 0);
    agx_dvfs_fill_afr_lim_off(cfg);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x7f0), 1);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x7f4), 0);
    CHECK_EQ(agx_dvfs_get32(cfg, 0x9c), 1300);
    CHECK_EQ(agx_dvfs_afr_crash_class(0x186a, 1, 1, 0), 1); /* lq5-e2 / dvfs-f2 */
    CHECK_EQ(agx_dvfs_afr_crash_class(0x186a, 1, 0, 0), 0); /* boot bit 0x400000 */
    CHECK_EQ(agx_dvfs_afr_crash_class(0, 1, 1, 0), 0);      /* no quantum: request 4 is never due */
    CHECK_EQ(agx_dvfs_afr_crash_class(0x186a, 1, 1, 1), 0); /* an AFR state (macOS) */
    CHECK_EQ(agx_dvfs_afr_crash_class(0x186a, 0, 1, 0), 0); /* +0x7f0 = 0 returns before domain 1 */
    CHECK(strncmp(agx_dvfs_check3_name(AGX_DVFS_GFX1_CRASHED), "UNSAFE", 6) == 0);
}

TEST(fixed_caps_fill_writes_the_four_model_override_words) {
    static uint8_t pb[0x12728];

    memset(pb, 0, sizeof pb);
    CHECK_EQ(agx_dvfs_fill_fixcaps(pb, 13), 0);
    CHECK_EQ(agx_dvfs_get32(pb, 0x461c), 1300); /* F1:0x193e0 */
    CHECK_EQ(agx_dvfs_get32(pb, 0x23d8), 1300); /* F1:0x18774 die 0 (PB+0x231c + 0xbc) */
    CHECK_EQ(agx_dvfs_get32(pb, 0x2db0), 1300); /* die 1 (PB+0x2cf4 + 0xbc) */
    CHECK_EQ(agx_dvfs_get32(pb, 0xb08), 1300);  /* F1:0x18d04 */
    CHECK_EQ(agx_dvfs_get32(pb, 0x4618), 0);    /* the caps themselves are the firmware's */
    CHECK_EQ(agx_dvfs_fill_fixcaps(pb, 0), -1);
}

/* power-tails-report.md (A): the perf-percent table and the firmware's demand mapping (F1:0x11950:228-262, asm F1:0x11d18-0x11d68) */
TEST(perf_pct_table_maps_zero_load_to_the_base_and_full_load_to_the_top) {
    static const uint32_t mhz[14] = {0, 338, 618, 796, 904, 979, 1084, 1180, 1232, 1290, 1374, 1446, 1530, 1620};
    static uint8_t b0[0x2850];
    uint32_t T[16] = {0};

    memset(b0, 0xa5, sizeof b0);
    CHECK_EQ(agx_dvfs_fill_perf_pct(b0, mhz, 14, 1), 0);
    for (unsigned i = 0; i < 16; i++)
        T[i] = i < 14 ? agx_dvfs_get32(b0, 0x1a24 + 4 * i) : 0;
    CHECK_EQ(T[0], 0);            /* i < cur */
    CHECK_EQ(T[1], 0);            /* cur: 100 * 0 / span */
    CHECK_EQ(T[5], 0x42480000u);  /* 979 MHz: 100 * 641 / 1282 = 50.0f exactly */
    CHECK_EQ(T[13], 0x42c80000u); /* 100.0f */
    CHECK_EQ(agx_dvfs_get32(b0, 0x1a24 + 4 * 14), 0xa5a5a5a5u); /* nothing past n */
    for (unsigned i = 2; i < 14; i++)
        CHECK(T[i] > T[i - 1]);   /* positive f32 bit patterns order like the values */
    CHECK_EQ(agx_dvfs_demand_model(0, T, 13), 100);      /* no load: the base state (macOS idles at P1) */
    CHECK_EQ(agx_dvfs_demand_model(10000, T, 13), 1300); /* full output: the top state */
    CHECK_EQ(agx_dvfs_demand_model(5000, T, 13), 500);   /* 50 %: exactly table entry 5 */
    CHECK_EQ(agx_dvfs_fill_perf_pct(b0, mhz, 14, 13), -1); /* cur must leave a span */
    CHECK_EQ(agx_dvfs_fill_perf_pct(b0, mhz, 1, 0), -1);
}

TEST(empty_perf_pct_table_reproduces_target_1200_and_1199) {
    const uint32_t Z[16] = {0};

    CHECK_EQ(agx_dvfs_demand_model(0, Z, 13), 1200);    /* gp-q1..q3: perf_req 1200, state 12 with no job (0/0 = NaN -> 0) */
    CHECK_EQ(agx_dvfs_demand_model(1, Z, 13), 1199);    /* any load: +inf -> 0xffffffff, + 1200 wraps (the ppm 1199 class, I) */
    CHECK_EQ(agx_dvfs_demand_model(10000, Z, 13), 1199);
}

TEST(utilisation_offsets_match_the_firmware_reads) {
    CHECK_EQ(AGX_DVFS_BLK0_UTIL_EN, 0x27e8);  /* F1:0x26b60:94 -> F1 0x10341c */
    CHECK_EQ(AGX_DVFS_PB_UTIL_IN, 0x121cc);   /* F1:0x11950:56 */
    CHECK_EQ(AGX_DVFS_PB_UTIL_OUT, 0xbcc);    /* F1:0x11950:154, read at :234 */
    CHECK_EQ(AGX_DVFS_PB_PERF_REQ, 0xbd4);    /* F1:0x11950:262 */
    CHECK_EQ(AGX_DVFS_BLK0_PERF_PCT, 0x1a24); /* F1:0x26b60:119 -> F1 0x1030ac */
}

TEST(guard4_lets_the_gp_q3_class_run_and_refuses_the_gp_p1_class) {
    /* quantum, AFR limiter off, caps 1300, mode 0, target 1200, tick moving: gp-q3 PASS, no force needed */
    CHECK_EQ(agx_dvfs_kick_check4(0x186a, 1300, 0, 1200, 1, 0, 0, 0), AGX_DVFS_OK);
    /* the same with the AFR limiter on: still the lq5-e2 class (the abort), needs the force word */
    CHECK_EQ(agx_dvfs_kick_check4(0x186a, 1300, 0, 1200, 1, 0, 1, 0), AGX_DVFS_TIMEOUT_CLASS);
    CHECK_EQ(agx_dvfs_kick_check4(0x186a, 1300, 0, 1200, 1, AGX_DVFS_FORCE_WORD, 1, 0), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check4(0x186a, 1300, 0, 1200, 0, 0, 0, 0), AGX_DVFS_TICK_STOPPED);
    CHECK_EQ(agx_dvfs_kick_check4(0x186a, 99, 0, 1200, 1, 0, 0, 0), AGX_DVFS_NO_CAP);
    /* idle-off without the quantum: gp-p1 TIMEOUT class */
    CHECK_EQ(agx_dvfs_kick_check4(0, 0, 0, 0, -1, 0, 0, 1), AGX_DVFS_IDLEOFF_NOQ);
    CHECK_EQ(agx_dvfs_kick_check4(0, 0, 0, 0, -1, AGX_DVFS_FORCE_WORD, 0, 1), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check4(0, 0, 0, 0, -1, 0, 0, 0), AGX_DVFS_OK); /* the default boot: unchanged */
    /* idle-off with the quantum (the target run) */
    CHECK_EQ(agx_dvfs_kick_check4(0x186a, 1300, 0, 100, 1, 0, 0, 1), AGX_DVFS_OK);
    CHECK(strncmp(agx_dvfs_check3_name(AGX_DVFS_IDLEOFF_NOQ), "UNSAFE", 6) == 0);
}

/* guard5: the idle power-off aware rule, with the values read out on hardware */
TEST(guard5_parked_off_is_the_designed_wake) {
    const uint32_t F = AGX_DVFS_FORCE_WORD;

    /* di-t1 (2026-11-20): quantum 186a, caps min 300, mode 2, target 0, tick clock stopped, lim1 0, pwrmgt 1, cur 0 sub 4: refused by check4 ... */
    CHECK_EQ(agx_dvfs_kick_check4(0x186a, 300, 2, 0, 0, F, 0, 1), AGX_DVFS_DUTY);
    /* ... and passes parked, with or without the force word */
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 300, 2, 0, 0, F, 0, 1, 0, 4), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 300, 2, 0, 0, 0, 0, 1, 0, 4), AGX_DVFS_OK);
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 300, 2, 0, -1, 0, 0, 1, 0, 4), AGX_DVFS_OK);
    /* du-t: pwr now cur 0 sub 4, same configuration */
    CHECK_EQ(agx_dvfs_parked_off(0x186a, 1, 0, 4), 1);
    /* du-u2 (GPU on, quantum, idle-off off): mode 0 target 100, caps 1300, tick moving: gp-q3 class passes as before */
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 1300, 0, 100, 1, 0, 0, 0, 1, 0), AGX_DVFS_OK);
    /* the freeze class while the GPU is ON stays refused, also with idle-off configured and the force word */
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 1300, 2, 0, 1, F, 0, 1, 1, 0), AGX_DVFS_DUTY);
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 1300, 2, 0, 1, F, 0, 1, 1, 4), AGX_DVFS_DUTY); /* sub 4 with the state still on: ec18 in progress */
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 99, 0, 1200, 1, F, 0, 1, 5, 0), AGX_DVFS_NO_CAP);
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 1300, 2, 0, 1, F, 0, 1, 0, 0), AGX_DVFS_DUTY); /* cur 0 but not the off sub-state */
    /* parked but a cap word < 100, or a bad mode: refused */
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 99, 2, 0, 0, F, 0, 1, 0, 4), AGX_DVFS_NO_CAP);
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 300, 1, 0, 0, F, 0, 1, 0, 4), AGX_DVFS_BAD_MODE);
    /* parked with the AFR limiter on: not covered, falls back to check4 (mode 2 -> refused, unforceable) */
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 300, 2, 0, 0, F, 1, 1, 0, 4), AGX_DVFS_DUTY);
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 300, 0, 100, 1, 0, 1, 1, 0, 4), AGX_DVFS_TIMEOUT_CLASS);
    /* idle-off with quantum 0 (gp-p1 class) is never parked */
    CHECK_EQ(agx_dvfs_parked_off(0, 1, 0, 4), 0);
    CHECK_EQ(agx_dvfs_kick_check5(0, 0, 0, 0, -1, 0, 0, 1, 0, 4), AGX_DVFS_IDLEOFF_NOQ);
    /* idle-off not configured: parked is false whatever the words say */
    CHECK_EQ(agx_dvfs_kick_check5(0x186a, 300, 2, 0, 0, F, 0, 0, 0, 4), AGX_DVFS_DUTY);
}

TEST(wake_trace_shows_off_then_ladder) {
    struct agx_pwrtr tr;

    agx_pwrtr_init(&tr);
    agx_pwrtr_add(&tr, 0, 0);
    agx_pwrtr_add(&tr, 1400, 1);
    agx_pwrtr_add(&tr, 9900, 4);
    agx_pwrtr_add(&tr, 14100, 7);
    agx_pwrtr_add(&tr, 16200, 10);
    agx_pwrtr_add(&tr, 17500, 13);
    CHECK_EQ(agx_pwrtr_wake_t(&tr), 1400);
    CHECK_EQ(agx_pwrtr_ladder(&tr), 5);
    agx_pwrtr_init(&tr);
    agx_pwrtr_add(&tr, 0, 0);
    CHECK_EQ(agx_pwrtr_wake_t(&tr), ~0ull);
}

TEST(wake_reset_decides_by_mode_parked_demand_and_the_once_per_busy_job_latch) {
    struct agx_wake_reset w;

    agx_wake_reset_init(&w, AGX_WAKE_RESET_JOB);
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 1300, 100), AGX_WRESET_JOB);
    CHECK_EQ(agx_wake_reset_decide(&w, 0, 1300, 100), AGX_WRESET_WAIT);  /* busy job done, GPU not parked yet */
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 100, 100), AGX_WRESET_NONE);   /* at the base: the wake already runs the full ladder */
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 50, 100), AGX_WRESET_NONE);
    CHECK_EQ(agx_wake_reset_decide(&w, 0, 100, 100), AGX_WRESET_NONE);   /* nothing to wait for when the demand is fine */
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 1300, 0), AGX_WRESET_NONE);    /* base 0: the block was not read */
    agx_wake_reset_issued(&w);
    CHECK_EQ(w.issued, 1u);
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 1300, 100), AGX_WRESET_NONE);  /* once per busy job: the reset job must not trigger another */
    agx_wake_reset_busy(&w);
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 1300, 100), AGX_WRESET_JOB);   /* a busy job ran again */
    agx_wake_reset_init(&w, AGX_WAKE_RESET_WORD);
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 1300, 100), AGX_WRESET_WORD);
    CHECK_EQ(agx_wake_reset_decide(&w, 0, 1300, 100), AGX_WRESET_WAIT);
    agx_wake_reset_init(&w, AGX_WAKE_RESET_OFF);
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 1300, 100), AGX_WRESET_NONE);
    agx_wake_reset_init(&w, 7); /* an unknown mode is off */
    CHECK_EQ(w.mode, (unsigned)AGX_WAKE_RESET_OFF);
    CHECK_EQ(agx_wake_reset_decide(&w, 1, 1300, 100), AGX_WRESET_NONE);
}
