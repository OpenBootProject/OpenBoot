// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the extended power block fill (win/gpu/agxkmd/core/agx_pwrblk2.h): the bytes for the M5 Pro inputs (F 13, base 1, 8 ms,
 * 0x30d40 AIC clocks, chip 0x18), the F / base dependence, the refusals, and that the two fills never write the same byte. */
#include <stdint.h>
#include <string.h>
#include "agx_test.h"
#include "agx_pwrblk.h"
#include "agx_pwrblk2.h"

static uint32_t rd32(const uint8_t *b, unsigned off)
{
    return b[off] | b[off + 1] << 8 | b[off + 2] << 16 | (uint32_t)b[off + 3] << 24;
}

static agx_pwrblk2_in m5(void)
{
    agx_pwrblk2_in in = {.b = {.max_state = 13, .base_pstate = 1, .sample_aic_clks = 0x30d40}, .chip_id = 0x18, .sample_ms = 8};
    return in;
}

TEST(m5_pro_inputs_give_the_pinned_bytes) {
    static uint8_t pb[0x12728];
    agx_pwrblk2_in in = m5();

    CHECK_EQ(agx_pwrblk2_fill(pb, &in), 0);
    CHECK_EQ(rd32(pb, 0x12310), 0x186a);   /* the GFX1 quantum word: fw+0x28e0 = 0x186a, 200000 / 6250 = 32 samples per window */
    CHECK_EQ(rd32(pb, 0x12314), 0);
    CHECK_EQ(rd32(pb, 0x4820), 1300);      /* F * 100 */
    CHECK_EQ(rd32(pb, 0x4ac8), 1300);
    CHECK_EQ(rd32(pb, 0x4acc), 1300);
    CHECK_EQ(rd32(pb, 0x4b30), 1200);      /* F * 100 - 100 */
    CHECK_EQ(rd32(pb, 0x4b34), 1300);
    CHECK_EQ(rd32(pb, 0x4728), 0x32);
    CHECK_EQ(rd32(pb, 0x47c8), 4);
    CHECK_EQ(rd32(pb, 0x47cc), 0x9c4);
    CHECK_EQ(rd32(pb, 0x47d0), 600);       /* gpu-se-engagement-criteria: the G17X override's 600 (H: order against configureSustained) */
    CHECK_EQ(rd32(pb, 0x4768), 100);       /* base * 100 */
    CHECK_EQ(rd32(pb, 0x22b0), 0x42c80000);/* float(base * 100) = 100.0 */
    CHECK_EQ(rd32(pb, 0x22b4), 0x44a28000);/* float(F * 100) = 1300.0 */
    CHECK_EQ(rd32(pb, 0xa84), 8);
    CHECK_EQ(rd32(pb, 0xa90), 0x3f000000);
    CHECK_EQ(rd32(pb, 0xaa0), 0x3e0b4396);
    CHECK_EQ(rd32(pb, 0xae4), 0x5dc00);
    CHECK_EQ(rd32(pb, 0xb44), 85);
    CHECK_EQ(rd32(pb, 0xb48), 50);
    CHECK_EQ(rd32(pb, 0xb50), 1);
    CHECK_EQ(rd32(pb, 0xc1c), 0x19000); /* FA stage 4: +400 */
    CHECK_EQ(rd32(pb, 0xc20), 0x100);
    CHECK_EQ(rd32(pb, 0x9cc), 0x271);
    CHECK_EQ(rd32(pb, 0xb4c), 6);          /* gpu-perf-reset-iters: the power-on catch-up resets only after 6 missed windows */
    CHECK_EQ(rd32(pb, 0xb54), 6);
    CHECK_EQ(rd32(pb, 0x36c8), 0x42000006);
    CHECK_EQ(pb[0x1cab], 0xff);            /* 0x7fff halfwords from the odd offset 0x1cab to 0x20aa */
    CHECK_EQ(pb[0x1cac], 0x7f);
    CHECK_EQ(pb[0x20aa], 0x7f);
    CHECK_EQ(pb[0x20ab], 0);
    CHECK_EQ(pb[0x1caa], 0);
    CHECK_EQ(rd32(pb, 0xa8), 0);           /* the AFR request word belongs to hw_afr, not to this table */
    CHECK_EQ(rd32(pb, 0xb4), 0);           /* DPE config (fuse derived): untouched */
    CHECK_EQ(rd32(pb, 0x11a4c), 0);        /* ApplePTD tables: untouched */
}

TEST(f_and_base_move_exactly_their_words) {
    static uint8_t a[0x12728], b[0x12728];
    agx_pwrblk2_in in = m5();

    CHECK_EQ(agx_pwrblk2_fill(a, &in), 0);
    in.b.max_state = 11;
    CHECK_EQ(agx_pwrblk2_fill(b, &in), 0);
    CHECK_EQ(rd32(b, 0x4820), 1100);
    CHECK_EQ(rd32(b, 0x4b30), 1000);
    CHECK_EQ(rd32(b, 0x22b4), 0x44898000); /* 1100.0f */
    CHECK_EQ(rd32(b, 0x47c8), rd32(a, 0x47c8));
    in = m5();
    in.b.base_pstate = 2;
    CHECK_EQ(agx_pwrblk2_fill(b, &in), 0);
    CHECK_EQ(rd32(b, 0x4768), 200);
    CHECK_EQ(rd32(b, 0x22b0), 0x43480000); /* 200.0f */
    CHECK_EQ(rd32(b, 0x4820), 1300);
}

TEST(inputs_the_table_was_not_derived_for_are_refused_and_nothing_is_written) {
    static uint8_t pb[0x12728], zero[0x12728];
    agx_pwrblk2_in in = m5();

    in.chip_id = 0x19;
    CHECK_EQ(agx_pwrblk2_fill(pb, &in), -1);
    in = m5(); in.chip_id = 0x1a;
    CHECK_EQ(agx_pwrblk2_fill(pb, &in), -1);
    in = m5(); in.sample_ms = 10;
    CHECK_EQ(agx_pwrblk2_fill(pb, &in), -1);
    in = m5(); in.b.sample_aic_clks = 240000;
    CHECK_EQ(agx_pwrblk2_fill(pb, &in), -1);
    in = m5(); in.b.base_pstate = 0;
    CHECK_EQ(agx_pwrblk2_fill(pb, &in), -1);
    in = m5(); in.b.max_state = 300;
    CHECK_EQ(agx_pwrblk2_fill(pb, &in), -1);
    CHECK(memcmp(pb, zero, sizeof pb) == 0);
}

TEST(the_two_fills_never_write_the_same_byte) {
    static uint8_t a[0x12728], b[0x12728];
    agx_pwrblk_in bin = {.max_state = 13, .base_pstate = 1, .sample_aic_clks = 0x30d40};
    agx_pwrblk2_in in = m5();
    unsigned n1 = 0, n2 = 0;

    CHECK_EQ(agx_pwrblk_fill(a, &bin), 0);
    CHECK_EQ(agx_pwrblk2_fill(b, &in), 0);
    for (unsigned i = 0; i < sizeof a; i++) {
        n1 += a[i] != 0;
        n2 += b[i] != 0;
        CHECK(!(a[i] && b[i]));
    }
    CHECK(n1 > 100 && n2 > 1000); /* the 0x7fff fill alone is 0x400 bytes */
}

TEST(every_table_entry_lies_inside_the_block_and_off_the_afr_word) {
    for (unsigned i = 0; i < sizeof agx_pwrblk2_tab / sizeof agx_pwrblk2_tab[0]; i++) {
        const agx_pwrblk2_ent *e = &agx_pwrblk2_tab[i];

        CHECK(e->off + e->nb <= 0x12728);
        CHECK(e->nb == 1 || e->nb == 2 || e->nb == 4);
        CHECK(!(e->off < 0xac && e->off + e->nb > 0xa8));
        if (i)
            CHECK(e->off > agx_pwrblk2_tab[i - 1].off); /* sorted, no entry twice */
    }
}
