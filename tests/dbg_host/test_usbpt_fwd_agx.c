// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Task H gap 3: el2_usbpt_irq_take with the GPU forwarder rows beside it (AGX_EXT), against the fake AIC of test_usbpt_fwd.c. Built twice by the Makefile:
 * -DAGX_EXT (the flag off: an empty USB table never reads the AIC and never offers the event to the GPU rows, today's defect) and -DAGX_EXT -DAGX_GUEST
 * (the empty table falls through to the GPU take, which reads the event once). The AIC event is read at most once in every row of the table. */
#include "dbg_test.h"
#include "aic.h"
#include "el2_vgic.h"
#include "fake_aic.h"
#include "el2_usbpt.h"
#include "el2_agx_fwd.h"
#include "agx_guest.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define V1 0x5cb
#define EV(v) ((1u << 16) | (v))

struct el2_usbpt_stat el2_usbpt_stat;
struct usbpt_irq_table el2_usbpt_tbl;
static u32 agx_tables_set;

/* the firmware's printf (types.h maps printf to it): the install line goes to the host console */
int debug_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}

void el2_vgic_set_agx_table(struct agx_fwd_table *t)
{
    agx_tables_set += t != NULL;
}

#ifdef AGX_GUEST
void el2_agx_guest_aic_report(void)
{
}
#endif

static void setup(bool usb_row, bool gpu_table)
{
    memset(&el2_usbpt_stat, 0, sizeof(el2_usbpt_stat));
    fake_aic_reset();
    usbpt_irq_init(&el2_usbpt_tbl);
    if (usb_row)
        CHECK(usbpt_irq_add(&el2_usbpt_tbl, V1, USBPT_INTID_XHCI(1), USBPT_TRIG_LEVEL, USBPT_OWN_XHCI, 1) == 0);
    memset(&el2_agx_tbl, 0, sizeof el2_agx_tbl);
    agx_fwd_init(&el2_agx_tbl);
    if (gpu_table)
        el2_agx_fwd_install();
}

/* who takes it, how many AIC reads: the host-tested table (agx_guest_take_plan) against the real take */
static void expect(bool usb_row, bool gpu_table, u32 event_owner_vector, int owner, bool taken, u32 acks, u32 line_intid)
{
    struct agx_take_in in = {true, !usb_row, false, gpu_table, owner};
    struct agx_take_out plan;

#ifdef AGX_GUEST
    in.guest = true;
#endif
    setup(usb_row, gpu_table);
    fake_aic_queue(EV(event_owner_vector));
    agx_guest_take_plan(&in, &plan);
    CHECK_EQ(el2_usbpt_irq_take(), taken);
    CHECK_EQ(fake_aic_count(FAKE_ACK), acks);
    CHECK_EQ(plan.aic_reads, acks);
    CHECK_EQ(plan.who != AGX_TAKE_NOBODY, taken);
    CHECK_EQ(fake_aic_count(FAKE_LINE), taken ? 1 : 0);
    if (taken)
        CHECK(fake_aic_rec(1)->op == FAKE_LINE && fake_aic_rec(1)->arg == line_intid && fake_aic_rec(1)->level);
    /* the AIC event is never read twice, and nothing but the ack and the line is done (automask 1: no MaskSet of ours) */
    CHECK(fake_aic_count(FAKE_ACK) <= 1);
    CHECK_EQ(fake_aic_count(FAKE_MASK) + fake_aic_count(FAKE_UNMASK), 0);
}

TEST(usb_table_with_a_row_usb_event_is_the_usb_rows)
{
    expect(true, true, V1, AGX_OWNER_USB, true, 1, 101);
    CHECK_EQ(el2_usbpt_stat.fwd[1], 1);
}

TEST(usb_table_with_a_row_gpu_event_is_offered_to_the_gpu_rows_after_one_read)
{
    expect(true, true, 2800, AGX_OWNER_GPU, true, 1, 140);
    expect(true, true, 2463, AGX_OWNER_GPU, true, 1, 141);
    CHECK_EQ(el2_usbpt_stat.foreign, 0);
}

TEST(usb_table_with_a_row_foreign_event_is_counted_not_forwarded)
{
    expect(true, true, 0x777, AGX_OWNER_NONE, false, 1, 0);
    CHECK_EQ(el2_usbpt_stat.foreign, 1);
}

#ifdef AGX_GUEST
TEST(empty_usb_table_gpu_event_is_taken_by_the_gpu_rows_with_one_read)
{
    expect(false, true, 2800, AGX_OWNER_GPU, true, 1, 140);
    expect(false, true, 2465, AGX_OWNER_GPU, true, 1, 142);
    CHECK_EQ(el2_usbpt_stat.foreign, 0); /* the USB statistics are not touched by a GPU event */
    CHECK_EQ(el2_usbpt_stat.fwd[1], 0);
}

TEST(empty_usb_table_foreign_event_costs_one_read_and_falls_to_the_unchanged_path)
{
    expect(false, true, 0x777, AGX_OWNER_NONE, false, 1, 0);
    expect(false, true, V1, AGX_OWNER_USB, false, 1, 0); /* a USB vector with no USB row: not the GPU's, the caller's unchanged path runs */
}

TEST(empty_usb_table_without_a_gpu_table_never_reads_the_aic)
{
    expect(false, false, 2800, AGX_OWNER_GPU, false, 0, 0);
}

TEST(empty_usb_table_no_event_is_not_counted_as_anything)
{
    setup(false, true);
    CHECK(!el2_usbpt_irq_take()); /* a maintenance IRQ: the AIC has nothing */
    CHECK_EQ(fake_aic_count(FAKE_ACK), 1);
    CHECK_EQ(fake_aic_count(FAKE_LINE), 0);
    CHECK_EQ(el2_usbpt_stat.foreign, 0);
}
#else
TEST(empty_usb_table_never_reads_the_aic_and_the_gpu_event_is_lost_flag_off)
{
    /* today's defect, kept byte for byte with AGX_GUEST off: the return comes before any read */
    expect(false, true, 2800, AGX_OWNER_GPU, false, 0, 0);
    expect(false, true, 0x777, AGX_OWNER_NONE, false, 0, 0);
}
#endif

TEST(install_prints_the_rows_and_sets_the_table_once)
{
    agx_tables_set = 0;
    setup(false, true);
    CHECK_EQ(agx_tables_set, 1);
    CHECK_EQ(el2_agx_tbl.n, 3 + (AGX_FWD_ROWS > 4 ? 4 : 0));
}
