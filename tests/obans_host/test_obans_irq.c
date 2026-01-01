// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* interrupt-driven completion of the core against the real mediator: N commands outstanding, the line rises, one obans_isr drains them with one head doorbell,
 * an empty CQ is not claimed, a completion that lands between the drain and the doorbell is not lost. */
#include <string.h>
#include "obans_rig.h"

#define T VANS_GUEST_TAGS

static u32 rd1(u32 lba, u32 slot)
{
    u8 c[10], st = 0xFF, sense[18];
    u32 tag = 0xFF;
    struct obans_sg sg = {DATA_BASE + 4096ull * slot, 4096};
    cdb_rw10(c, 0x28, lba, 1);
    CHECK_EQ(rig_scsi(&R, c, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    return tag;
}

TEST(obans_irq_one_isr_drains_n_completions_with_one_head_doorbell)
{
    static const u32 counts[] = {1, 8, T - 1, T};
    for (u32 c = 0; c < sizeof counts / sizeof counts[0]; c++) {
        u32 n = counts[c], hw[VANS_GUEST_TAGS], bad = 0, db0;
        u64 done[OBANS_MASK_WORDS] = {0};
        u8 st, sense[18];
        rig_init(&R, 4096);
        CHECK_EQ(rig_start(&R), 0);
        R.hold = true;
        for (u32 i = 0; i < n; i++) {
            CHECK_EQ(rd1(100 + i, i), i);
            hw[i] = R.f.last_tag;
        }
        for (u32 i = 0; i < n; i++)
            rig_complete(&R, hw[i], 0);
        nvme_med_poll(&R.m, 1); /* an EL2 exit walks the hardware CQ: the guest CQ fills and the line rises */
        CHECK_EQ(R.f.spi_level, 1);
        db0 = R.n_cqdb;
        CHECK_EQ(obans_isr(&R.a, done), n); /* the interrupt */
        CHECK_EQ(done[0], n == 32 ? ~0u : (1u << n) - 1);
        CHECK_EQ(R.n_cqdb - db0, n == T ? 2u : 1u); /* a full ring (T - 1 slots) holds the last CQE until the first head write; the look after it takes that one */
        CHECK_EQ(R.f.spi_level, 0);                 /* the head caught up: the line fell before the ISR returned */
        for (u32 i = 0; i < n; i++) {
            CHECK_EQ(obans_complete(&R.a, i, &st, sense, 18), 0);
            CHECK_EQ(st, OBANS_SC_GOOD);
            rig_disk_check(rig_va(DATA_BASE + 4096ull * i), 100 + i, 4096, &bad);
        }
        CHECK_EQ(bad, 0);
        CHECK_EQ(R.a.used[0], 0);
    }
}

TEST(obans_irq_empty_cq_is_not_claimed)
{
    u64 done[OBANS_MASK_WORDS] = {0xFF}, db0;
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    db0 = R.n_cqdb;
    CHECK_EQ(obans_isr(&R.a, done), 0);
    CHECK_EQ(done[0], 0);
    CHECK_EQ(R.n_cqdb, db0); /* nothing consumed, no doorbell */
}

static u32 late_hw;

static void complete_late(struct rig *r, u32 off)
{
    if (off == VANS_DB_IOCQ && late_hw) {
        rig_complete(r, late_hw, 0);
        late_hw = 0;
    }
}

TEST(obans_irq_completion_between_drain_and_doorbell_is_not_lost)
{
    u32 a, b, hw_a, hw_b, db0;
    u64 done[OBANS_MASK_WORDS] = {0};
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    a = rd1(10, 0), hw_a = R.f.last_tag;
    b = rd1(11, 1), hw_b = R.f.last_tag;
    rig_complete(&R, hw_a, 0);
    nvme_med_poll(&R.m, 1);
    CHECK_EQ(R.f.spi_level, 1);
    late_hw = hw_b; /* the hardware finishes b as the head doorbell for a is written */
    R.on_wr = complete_late;
    db0 = R.n_cqdb;
    CHECK_EQ(obans_isr(&R.a, done), 2);
    CHECK_EQ(done[0], (1u << a) | (1u << b)); /* the look after the doorbell found b: no wait for the next interrupt */
    CHECK_EQ(R.n_cqdb - db0, 2u);
    CHECK_EQ(R.f.spi_level, 0);
    CHECK_EQ(obans_isr(&R.a, done), 0);
}
