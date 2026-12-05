// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the power block fill (win/gpu/agxkmd/core/agx_pwrblk.h): the soft single-precision helpers against the host FPU, and the bytes
 * the fill writes for the M5 Pro inputs (gpu-num-perf-states 13, gpu-perf-base-pstate 1, gpu-pwr-sample-period-aic-clks 0x30d40). */
#include <stdint.h>
#include <string.h>
#include "agx_test.h"
#include "agx_pwrblk.h"

static uint32_t bits(float x)
{
    uint32_t u;
    memcpy(&u, &x, 4);
    return u;
}

static uint32_t rd32(const uint8_t *b, unsigned off)
{
    return b[off] | b[off + 1] << 8 | b[off + 2] << 16 | (uint32_t)b[off + 3] << 24;
}

TEST(soft_division_is_bit_identical_to_the_fpu) {
    for (uint32_t d = 1; d < 5000; d += (d < 400 ? 1 : 37))
        for (uint32_t n = 1; n < 5000; n += (n < 400 ? 1 : 41)) {
            volatile float fn = (float)n, fd = (float)d;
            CHECK_EQ(agx_f32_div(n, d, 0), bits(fn / fd));
            CHECK_EQ(agx_f32_div(n, d, 1), bits(-(fn / fd)));
        }
    CHECK_EQ(agx_f32_div((1u << 24) - 1, (1u << 24) - 3, 0), bits((float)((1u << 24) - 1) / (float)((1u << 24) - 3)));
    CHECK_EQ(agx_f32_div(0, 5, 0), 0);
}

TEST(soft_ucvtf_rounds_to_nearest_even) {
    uint32_t v[] = {0, 1, 2, 3, 95, 1300, 4070, 0xfe6, 0x30d40, (1u << 24) + 1, (1u << 24) + 3, 0x7fffffffu, 0xffffffffu, 0x80000001u};

    for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++) {
        volatile float f = (float)v[i];
        CHECK_EQ(agx_f32_from_u32(v[i]), bits(f));
    }
}

TEST(m5_pro_inputs_give_the_pinned_bytes) {
    static uint8_t pb[0x12728];
    agx_pwrblk_in in = {.max_state = 13, .base_pstate = 1, .sample_aic_clks = 0x30d40};

    CHECK_EQ(agx_pwrblk_fill(pb, &in), 0);
    CHECK_EQ(rd32(pb, 0x04), 0x30d40);
    CHECK_EQ(rd32(pb, 0x08), 0x30d40);
    CHECK_EQ(rd32(pb, 0x10), 4);
    CHECK_EQ(rd32(pb, 0x14), 0x3f800000);
    CHECK_EQ(rd32(pb, 0x2c), 1);
    CHECK_EQ(rd32(pb, 0x50), 100);
    CHECK_EQ(rd32(pb, 0x6c), 1);
    CHECK_EQ(rd32(pb, 0x70), 1);
    CHECK_EQ(rd32(pb, 0x90), 100);
    CHECK_EQ(rd32(pb, 0x9d8), 0x3f7f2e9f);  /* 312/313 */
    CHECK_EQ(rd32(pb, 0x9e0), 0x3b516154);  /* 1/313 */
    CHECK_EQ(rd32(pb, 0x9e8), 0x3ca59586);
    CHECK_EQ(rd32(pb, 0x9f0), 0);
    CHECK_EQ(rd32(pb, 0x9f4), 0x457e6000);  /* 4070.0f */
    CHECK_EQ(rd32(pb, 0x9f8), 0x40a90fdb);
    CHECK_EQ(rd32(pb, 0xa00), 0xbea389c0);  /* -1300/4070 */
    CHECK_EQ(rd32(pb, 0xa04), 40);
    CHECK_EQ(rd32(pb, 0xa08), 1300);
    CHECK_EQ(rd32(pb, 0xa0c), 1300);
    CHECK_EQ(rd32(pb, 0xa18), 4070);
    CHECK_EQ(rd32(pb, 0xa4c), 1300);
    CHECK_EQ(rd32(pb, 0xb3c), 75);
    CHECK_EQ(rd32(pb, 0xb58), 1);
    CHECK_EQ(rd32(pb, 0xb60), 0x3f4ccccd);  /* 4/5 */
    CHECK_EQ(rd32(pb, 0xb68), 0x3e4ccccd);  /* 1/5 */
    CHECK_EQ(rd32(pb, 0xb64), 0x3f7eb852);  /* 199/200 */
    CHECK_EQ(rd32(pb, 0xb6c), 0x3ba3d70a);  /* 1/200 */
    CHECK_EQ(rd32(pb, 0xb70), 0x3f850e56);
    CHECK_EQ(rd32(pb, 0xb80), 0x40600000);
    CHECK_EQ(rd32(pb, 0xb7c), 0x42be0000);  /* 95.0f */
    CHECK_EQ(rd32(pb, 0xb88), 0x414a1af3);  /* 1200/95 */
    CHECK_EQ(rd32(pb, 0xb8c), 100);
    CHECK_EQ(rd32(pb, 0xb90), 1300);
    CHECK_EQ(rd32(pb, 0xb94), 100);
    CHECK_EQ(rd32(pb, 0xba0), 74);
    CHECK_EQ(rd32(pb, 0xba8), 1);
    CHECK_EQ(rd32(pb, 0xbd4), 100);
    CHECK_EQ(rd32(pb, 0x4124), 1300);
    CHECK_EQ(rd32(pb, 0x22d4), 0x42c80000);
    CHECK_EQ(rd32(pb, 0x22d8), 1300);
    CHECK_EQ(rd32(pb, 0x22e0), 0x3f4ccccd);
    CHECK_EQ(rd32(pb, 0x22e4), 0x3e4ccccd);
    /* the AFR request word and the region the fill does not own stay untouched */
    CHECK_EQ(rd32(pb, 0xa8), 0);
    CHECK_EQ(rd32(pb, 0xb4), 0);
    CHECK_EQ(rd32(pb, 0x12158), 0);
}

TEST(the_fill_keeps_a_previously_written_afr_word_and_refuses_bad_base_states) {
    uint8_t pb[0x4200];
    uint8_t b0[0x1200];
    agx_pwrblk_in in = {.max_state = 13, .base_pstate = 1, .sample_aic_clks = 0x30d40};

    memset(pb, 0, sizeof pb);
    memset(b0, 0, sizeof b0);
    pb[0xa8] = 7;
    CHECK_EQ(agx_pwrblk_fill(pb, &in), 0);
    CHECK_EQ(pb[0xa8], 7);
    agx_pwrblk_fill_blk0(b0, &in);
    CHECK_EQ(rd32(b0, 0x10e0), 13);
    in.base_pstate = 0;
    memset(pb, 0, sizeof pb);
    CHECK_EQ(agx_pwrblk_fill(pb, &in), -1);
    in.base_pstate = 14;
    CHECK_EQ(agx_pwrblk_fill(pb, &in), -1);
    for (unsigned i = 0; i < sizeof pb; i++)
        if (pb[i]) {
            CHECK_EQ(i, 0xffffffffu);
            break;
        }
}
