// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* el2_usbpt_irq_take (el2_usbpt_fwd.c) against a fake AIC and a fake vGIC: one table row vector V -> INTID 101 (and 102 for the two-port test). */
#include "dbg_test.h"
#include "aic.h"
#include "el2_vgic.h"
#include "fake_aic.h"
#include "el2_usbpt.h"
#include <string.h>

#define V1 0x5cb
#define V2 0x5ab
#define EV(v) ((1u << 16) | (v))

struct el2_usbpt_stat el2_usbpt_stat;
struct usbpt_irq_table el2_usbpt_tbl;

static void setup(u32 ports)
{
    memset(&el2_usbpt_stat, 0, sizeof(el2_usbpt_stat));
    fake_aic_reset();
    usbpt_irq_init(&el2_usbpt_tbl);
    if (ports & 2)
        CHECK(usbpt_irq_add(&el2_usbpt_tbl, V1, USBPT_INTID_XHCI(1), USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1) == 0);
    if (ports & 4)
        CHECK(usbpt_irq_add(&el2_usbpt_tbl, V2, USBPT_INTID_XHCI(2), USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 2) == 0);
}

TEST(take_forwards_table_event)
{
    setup(2);
    fake_aic_queue(EV(V1));
    CHECK(el2_usbpt_irq_take());
    CHECK_EQ(fake_aic_count(FAKE_LINE), 1);
    CHECK(fake_aic_rec(1)->op == FAKE_LINE && fake_aic_rec(1)->arg == 101 && fake_aic_rec(1)->level);
    CHECK_EQ(el2_usbpt_stat.fwd[1], 1);
    CHECK_EQ(el2_usbpt_stat.fwd_vcpu[0], 1);
    CHECK_EQ(el2_usbpt_stat.foreign, 0);
    /* automask 1 (measured, UP3): the IACK read masked the vector, no write of ours */
    CHECK_EQ(fake_aic_count(FAKE_MASK) + fake_aic_count(FAKE_UNMASK), 0);
    CHECK_EQ(fake_aic_nrec(), 2); /* the ack and the line, nothing else */
}

TEST(take_counts_the_17th_vcpu_and_drops_nothing_below_the_table_end)
{
    setup(2);
    fake_aic_set_vcpu(16); /* an INPUT_SVC=tick guest has 17 vCPUs: the row must exist */
    fake_aic_queue(EV(V1));
    CHECK(el2_usbpt_irq_take());
    CHECK_EQ(el2_usbpt_stat.fwd_vcpu[16], 1);
    fake_aic_set_vcpu(EL2_USBPT_VCPUS); /* past the table: counted nowhere, nothing written out of bounds */
    fake_aic_queue(EV(V1));
    CHECK(el2_usbpt_irq_take());
    CHECK_EQ(el2_usbpt_stat.fwd[1], 2);
    fake_aic_set_vcpu(0);
}

TEST(take_masks_when_aic_does_not)
{
    setup(2);
    el2_usbpt_tbl.automask = 0;
    fake_aic_queue(EV(V1));
    CHECK(el2_usbpt_irq_take());
    CHECK_EQ(fake_aic_count(FAKE_MASK), 1);
    CHECK(fake_aic_rec(1)->op == FAKE_MASK && fake_aic_rec(1)->arg == V1); /* MaskSet before the raise */
    CHECK(fake_aic_rec(2)->op == FAKE_LINE);
}

TEST(take_foreign_hw_event)
{
    setup(2);
    fake_aic_queue(EV(V1 + 1));
    CHECK(!el2_usbpt_irq_take());
    CHECK_EQ(el2_usbpt_stat.foreign, 1);
    CHECK_EQ(fake_aic_count(FAKE_LINE), 0);
    CHECK_EQ(fake_aic_count(FAKE_MASK) + fake_aic_count(FAKE_UNMASK), 0);
    CHECK_EQ(el2_usbpt_stat.fwd[1], 0);
}

TEST(take_non_hw_event)
{
    setup(2);
    fake_aic_queue((4u << 16) | 1); /* an IPI-type event */
    CHECK(!el2_usbpt_irq_take());
    CHECK_EQ(el2_usbpt_stat.foreign, 1);
    CHECK_EQ(fake_aic_count(FAKE_LINE), 0);
    CHECK_EQ(fake_aic_count(FAKE_MASK) + fake_aic_count(FAKE_UNMASK), 0);
    CHECK_EQ(el2_usbpt_stat.fwd[1], 0);
}

TEST(take_no_event)
{
    setup(2);
    CHECK(!el2_usbpt_irq_take()); /* a maintenance IRQ: the AIC has nothing */
    CHECK_EQ(el2_usbpt_stat.foreign, 0);
    CHECK_EQ(fake_aic_nrec(), 1);
}

TEST(take_without_table_never_reads_aic)
{
    setup(0);
    fake_aic_queue(EV(V1));
    CHECK(!el2_usbpt_irq_take());
    CHECK_EQ(fake_aic_count(FAKE_ACK), 0);
    CHECK_EQ(fake_aic_nrec(), 0);
    CHECK_EQ(el2_usbpt_stat.foreign, 0);
}

TEST(take_two_ports)
{
    setup(6);
    fake_aic_queue(EV(V1));
    fake_aic_queue(EV(V2));
    CHECK(el2_usbpt_irq_take());
    CHECK(el2_usbpt_irq_take());
    CHECK(fake_aic_rec(1)->op == FAKE_LINE && fake_aic_rec(1)->arg == 101);
    CHECK(fake_aic_rec(3)->op == FAKE_LINE && fake_aic_rec(3)->arg == 102);
    CHECK_EQ(el2_usbpt_stat.fwd[1], 1);
    CHECK_EQ(el2_usbpt_stat.fwd[2], 1);
}

TEST(table_rows)
{
    setup(6);
    CHECK_EQ(el2_usbpt_tbl.n, 2);
    CHECK(usbpt_irq_by_intid(&el2_usbpt_tbl, 101) && usbpt_irq_by_intid(&el2_usbpt_tbl, 102));
    CHECK(!usbpt_irq_by_intid(&el2_usbpt_tbl, 96));
    CHECK(!usbpt_irq_by_intid(&el2_usbpt_tbl, 97));
    CHECK(!usbpt_irq_by_intid(&el2_usbpt_tbl, 0));
    CHECK(usbpt_irq_by_model_vector(&el2_usbpt_tbl, 0x200, 0x200 + 101 - 32));
    CHECK(usbpt_irq_by_model_vector(&el2_usbpt_tbl, 0x200, 0x200 + 102 - 32));
    CHECK_EQ(el2_usbpt_tbl.automask, 1);
}

/* the guest's EOI as usbpt_fold_eoi drives it: the plan's steps run in order against the fakes */
static void run_eoi(const struct usbpt_irq_row *row)
{
    struct usbpt_step steps[2];
    int n = usbpt_eoi_plan(row, steps);

    for (int i = 0; i < n; i++) {
        if (steps[i].op == USBPT_STEP_LINE0)
            el2_vgic_spi_line_now(steps[i].arg, false);
        else
            aic_unmask_irq(steps[i].arg);
    }
}

TEST(eoi_order_line_before_unmask)
{
    setup(2);
    fake_aic_queue(EV(V1));
    CHECK(el2_usbpt_irq_take());
    run_eoi(&el2_usbpt_tbl.row[0]);
    CHECK(fake_aic_rec(2)->op == FAKE_LINE && fake_aic_rec(2)->arg == 101 && !fake_aic_rec(2)->level);
    CHECK(fake_aic_rec(3)->op == FAKE_UNMASK && fake_aic_rec(3)->arg == V1);
    CHECK_EQ(fake_aic_nrec(), 4);
}

TEST(refire_after_unmask)
{
    setup(2);
    fake_aic_queue(EV(V1));
    CHECK(el2_usbpt_irq_take());
    run_eoi(&el2_usbpt_tbl.row[0]);
    fake_aic_queue(EV(V1)); /* the level was still asserted: the AIC delivers again after the unmask */
    CHECK(el2_usbpt_irq_take());
    const struct fake_rec *last = fake_aic_rec(fake_aic_nrec() - 1);
    CHECK(last->op == FAKE_LINE && last->arg == 101 && last->level);
    CHECK_EQ(fake_aic_count(FAKE_UNMASK), 1);
    CHECK_EQ(el2_usbpt_stat.fwd[1], 2);
}
