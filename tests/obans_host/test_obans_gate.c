// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* the glue's pure decisions (win/storage/obans/storport/obans_gate.h): the poll timer, the entry into the core, the SRBs a reset completes, and the hold of the tags it aborted until their quiet point. */
#include <string.h>
#define OB_BARRIER() __sync_synchronize()
#include "obans_gate.h"
#include "obans_rig.h"

#define ORPHANS 1u /* a mask that stays non-zero: only CAP.TO can end the hold */
/* a tag mask with the given tags of the first word, and the helpers of the old one-word interface over the new one */
#define TM(x) ((const u64[OBANS_MASK_WORDS]){(x)})
static u64 take_due(struct ob_gate *g, u32 orphans, u64 now)
{
    u64 d[OBANS_MASK_WORDS];
    ob_gate_take_due(g, orphans, now, d);
    CHECK_EQ(d[1] | d[2] | d[3], 0);
    return d[0];
}

TEST(obans_gate_no_timer_when_nothing_is_live_or_held)
{
    struct ob_gate g;
    memset(&g, 0, sizeof(g));
    CHECK_EQ(ob_gate_next_us(&g, false, 5000), 0);
}

TEST(obans_gate_a_live_tag_gets_the_watchdog_period_unless_a_tag_is_held)
{
    struct ob_gate g;
    memset(&g, 0, sizeof(g));
    CHECK_EQ(ob_gate_next_us(&g, true, 5000), OB_WDOG_US);
    ob_gate_reset_done(&g, TM(1u << 7), 1000, 20000000); /* a held tag with its deadline 20 s away */
    CHECK_EQ(ob_gate_next_us(&g, true, 1000), OB_POLL_US);
}

/* one READ whose hardware completion the mediator has walked into the guest CQ (the line is up); the interrupt either reaches obans_isr or is dropped */
static void read_in_the_cq(struct ob_gate *g)
{
    u32 tag;
    u8 st, sense[18], cdb[10];
    struct obans_sg sg = {DATA_BASE, 4096};
    memset(g, 0, sizeof(*g));
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    cdb_rw10(cdb, 0x28, 700, 1);
    CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    rig_complete(&R, R.f.last_tag, 0);
    nvme_med_poll(&R.m, 1);
    CHECK_EQ(R.f.spi_level, 1);
}

TEST(obans_gate_watchdog_finds_nothing_when_the_interrupt_was_delivered)
{
    struct ob_gate g;
    u64 done[OBANS_MASK_WORDS] = {0};
    read_in_the_cq(&g);
    if (obans_isr(&R.a, done))
        ob_gate_irq(&g);
    CHECK_EQ(done[0], 1);
    ob_gate_tick(&g, obans_poll(&R.a, done) != 0); /* the watchdog tick finds the CQ empty */
    CHECK_EQ(g.finds, 0);
    CHECK_EQ(ob_gate_next_us(&g, true, 0), OB_WDOG_US);
}

TEST(obans_gate_watchdog_counts_a_dropped_interrupt_and_polls_fast_until_one_arrives)
{
    struct ob_gate g;
    u64 done[OBANS_MASK_WORDS] = {0};
    read_in_the_cq(&g);
    ob_gate_tick(&g, obans_poll(&R.a, done) != 0); /* the interrupt never ran obans_isr: the tick finds the completion */
    CHECK_EQ(done[0], 1);
    CHECK_EQ(g.finds, 1);
    CHECK_EQ(ob_gate_next_us(&g, true, 0), OB_POLL_US);
    ob_gate_irq(&g); /* an interrupt shows up again: the next tick, empty or not, goes back to the watchdog period */
    ob_gate_tick(&g, false);
    CHECK_EQ(ob_gate_next_us(&g, true, 0), OB_WDOG_US);
}

TEST(obans_gate_wakes_for_a_held_tag_no_later_than_its_deadline)
{
    struct ob_gate g;
    memset(&g, 0, sizeof(g));
    ob_gate_reset_done(&g, TM(1u << 7), 1000, 20000000);
    CHECK_EQ(ob_gate_next_us(&g, false, 1000), OB_POLL_US);   /* no live tag: the period, a new request is polled at once */
    CHECK_EQ(ob_gate_next_us(&g, false, 20000700), 300);      /* the deadline is nearer than a period */
    CHECK_EQ(ob_gate_next_us(&g, true, 20000700), 300);
    CHECK_EQ(ob_gate_next_us(&g, false, 30000000), 1);        /* overdue: now */
}

TEST(obans_gate_take_due_returns_each_tag_once_at_its_deadline)
{
    struct ob_gate g;
    memset(&g, 0, sizeof(g));
    ob_gate_reset_done(&g, TM(0x05), 1000, 3000);
    CHECK_EQ(take_due(&g, ORPHANS, 3999), 0);
    CHECK_EQ(take_due(&g, ORPHANS, 4000), 0x05);
    CHECK_EQ(take_due(&g, ORPHANS, 9999), 0);
    CHECK_EQ(g.held[0] | g.held[1] | g.held[2] | g.held[3], 0);
}

TEST(obans_gate_second_reset_keeps_the_first_deadline_of_a_held_tag)
{
    struct ob_gate g;
    memset(&g, 0, sizeof(g));
    ob_gate_reset_done(&g, TM(0x03), 0, 20000000);
    ob_gate_reset_done(&g, TM(0x13), 19000000, 20000000); /* a second reset: tags 0 and 1 are already held, tag 4 is new */
    CHECK_EQ(take_due(&g, ORPHANS, 20000000), 0x03);   /* not postponed */
    CHECK_EQ(take_due(&g, ORPHANS, 38999999), 0);
    CHECK_EQ(take_due(&g, ORPHANS, 39000000), 0x10);   /* the new tag waits its own period */
}

/* tags above 63 live in the later words of the masks: held, due, kept and dropped as the first word's are */
TEST(obans_gate_masks_cross_the_64_bit_words)
{
    struct ob_gate g;
    u64 m[OBANS_MASK_WORDS] = {0}, due[OBANS_MASK_WORDS];
    memset(&g, 0, sizeof(g));
    OBANS_M_SET(m, 3);
    OBANS_M_SET(m, 64);
    OBANS_M_SET(m, 130);
    OBANS_M_SET(m, 255);
    ob_gate_reset_done(&g, m, 1000, 3000);
    CHECK(OBANS_M_TEST(g.held, 255) && OBANS_M_TEST(g.held, 64) && !OBANS_M_TEST(g.held, 65));
    CHECK_EQ(ob_gate_next_us(&g, false, 1000), OB_POLL_US);
    CHECK_EQ(ob_gate_next_us(&g, false, 3900), 100); /* the deadline of tags above 63 is honoured */
    CHECK(!ob_gate_take_due(&g, ORPHANS, 3999, due));
    CHECK(ob_gate_take_due(&g, ORPHANS, 4000, due));
    CHECK(OBANS_M_TEST(due, 3) && OBANS_M_TEST(due, 64) && OBANS_M_TEST(due, 130) && OBANS_M_TEST(due, 255));
    CHECK(!ob_mask_any(g.held));
}

struct rcx {
    u64 got[OBANS_MASK_WORDS];
    int n;
};

static void complete_cb(void *ctx, const u64 *tags)
{
    struct rcx *c = ctx;
    u8 st, sense[18];
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++) {
        if (!OBANS_M_TEST(tags, t))
            continue;
        CHECK_EQ(obans_complete(&R.a, t, &st, sense, 18), 0);
        CHECK_EQ(st, OBANS_SC_BUSY);
        CHECK_EQ(obans_complete(&R.a, t, &st, sense, 18), -1); /* none twice */
        c->got[t >> 6] |= 1ull << (t & 63);
        c->n++;
    }
}

/* five READs in flight, a reset: the core reports them aborted once; the gate holds them, the tags stay used until the quiet point, then each completes BUSY once */
TEST(obans_gate_reset_holds_aborted_tags_until_the_quiet_point)
{
    struct ob_gate g;
    struct rcx c = {{0}, 0};
    u32 tag;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st, sense[18], cdb[10];
    struct obans_sg sg;
    memset(&g, 0, sizeof(g));
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    for (u32 i = 0; i < 5; i++) {
        sg.pa = DATA_BASE + 4096ull * i, sg.len = 4096;
        cdb_rw10(cdb, 0x28, 300 + i, 1);
        CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    }
    CHECK_EQ(obans_reset(&R.a), 0);
    obans_isr(&R.a, done);
    CHECK_EQ(done[0], 0x1F);
    ob_gate_reset_done(&g, done, 0, R.a.to_us);
    CHECK(obans_orphan_mask(&R.a)); /* the hardware never answers: only CAP.TO ends the hold */
    ob_gate_quiet_point(&g, &R.a, obans_orphan_mask(&R.a), R.a.to_us - 1, complete_cb, &c); /* one microsecond early */
    CHECK_EQ(c.n, 0);
    CHECK_EQ(R.a.used[0], 0x1F); /* held: the tags are not free for new requests */
    ob_gate_quiet_point(&g, &R.a, obans_orphan_mask(&R.a), R.a.to_us, complete_cb, &c);
    CHECK_EQ(c.got[0], 0x1F);
    CHECK_EQ(c.n, 5);
    CHECK_EQ(R.a.used[0], 0);
}

/* the mediator has reaped every orphan of the reset: the held tags are due at that tick, 17 s before CAP.TO */
TEST(obans_gate_quiet_point_is_due_when_the_orphan_mask_is_zero)
{
    struct ob_gate g;
    struct rcx c = {{0}, 0};
    u32 tag, mask;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st, sense[18], cdb[10];
    struct obans_sg sg;
    memset(&g, 0, sizeof(g));
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    for (u32 i = 0; i < 3; i++) {
        sg.pa = DATA_BASE + 4096ull * i, sg.len = 4096;
        cdb_rw10(cdb, 0x28, 300 + i, 1);
        CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    }
    CHECK_EQ(obans_reset(&R.a), 0);
    obans_isr(&R.a, done);
    ob_gate_reset_done(&g, done, 0, 20000000);
    mask = obans_orphan_mask(&R.a);
    CHECK_EQ(__builtin_popcount(mask), 3);
    CHECK(!ob_gate_quiet_due(&g, mask, 2999));
    CHECK(!ob_gate_quiet_due(&g, mask, 19999999)); /* a non-zero mask waits for CAP.TO */
    CHECK(ob_gate_quiet_due(&g, mask, 20000000));
    for (u32 i = 0; i < 64; i++)
        if (R.pend[i].used)
            rig_complete(&R, R.pend[i].hwtag, 0);
    mask = obans_orphan_mask(&R.a);
    CHECK_EQ(mask, 0);
    CHECK(ob_gate_quiet_due(&g, mask, 3000));
    ob_gate_quiet_point(&g, &R.a, mask, 3000, complete_cb, &c);
    CHECK_EQ(c.got[0], 0x7);
    CHECK_EQ(R.a.used[0], 0);
    CHECK(!ob_gate_quiet_due(&g, mask, 3001)); /* nothing held any more */
}

/* a bounced READ aborted by a reset: the bounce buffer stays busy until the quiet point, is released there (after the completion, which quarantines it), and only once */
TEST(obans_gate_bounce_buffer_is_released_at_the_quiet_point_and_only_once)
{
    struct ob_gate g;
    struct rcx c = {{0}, 0};
    u32 tag, tag2 = 99;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st, sense[18], cdb[10], host[0x2000];
    struct obans_sg sg[2] = {{DATA_BASE, 0x1800}, {DATA_BASE + 0x4000, 0x800}}; /* unaligned middle: bounces */
    memset(&g, 0, sizeof(g));
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    cdb_rw10(cdb, 0x28, 9, 2);
    CHECK_EQ(rig_scsi(&R, cdb, 10, sg, 2, host, 0x2000, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(obans_reset(&R.a), 0);
    obans_isr(&R.a, done);
    ob_gate_reset_done(&g, done, 0, 1000);
    ob_gate_quiet_point(&g, &R.a, ORPHANS, 999, complete_cb, &c);
    CHECK_EQ(c.n, 0);
    CHECK_EQ(rig_scsi(&R, cdb, 10, sg, 2, host, 0x2000, true, &tag2, &st, sense), OBANS_BUSY); /* before the quiet point */
    ob_gate_quiet_point(&g, &R.a, ORPHANS, 1000, complete_cb, &c);
    CHECK_EQ(c.n, 1);
    CHECK(!obans_bounce_quarantined(&R.a));
    R.a.bounce_quar = true; /* a quarantine from somewhere else: a quiet point with nothing due must not release it */
    ob_gate_quiet_point(&g, &R.a, ORPHANS, 5000, complete_cb, &c);
    CHECK(obans_bounce_quarantined(&R.a));
    R.a.bounce_quar = false;
    R.hold = false;
    cdb_rw10(cdb, 0x28, 500, 2);
    CHECK_EQ(rig_scsi(&R, cdb, 10, sg, 2, host, 0x2000, true, &tag2, &st, sense), OBANS_SUBMITTED);
}

/* five READs in flight with an SRB each, a reset; returns the aborted tags. R.hold stays set. */
static void five_reads_reset(struct ob_gate *g, void *srb[OBANS_MAX_TAGS], u8 fake[5], u64 done[OBANS_MASK_WORDS])
{
    u32 tag;
    u8 st, sense[18], cdb[10];
    struct obans_sg sg;
    memset(g, 0, sizeof(*g));
    memset(srb, 0, OBANS_MAX_TAGS * sizeof(*srb));
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    for (u32 i = 0; i < 5; i++) {
        sg.pa = DATA_BASE + 4096ull * i, sg.len = 4096;
        cdb_rw10(cdb, 0x28, 300 + i, 1);
        CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
        srb[tag] = &fake[i];
    }
    CHECK_EQ(obans_reset(&R.a), 0);
    obans_isr(&R.a, done);
}

struct bcx {
    void *got[OBANS_MAX_TAGS];
    int n;
};

static void bus_reset_cb(void *ctx, void *srb)
{
    struct bcx *b = ctx;
    b->got[b->n++] = srb;
}

/* the reset completes every live SRB once and forgets it: a later quiet point finds no SRB */
TEST(obans_gate_reset_completes_each_live_srb_once)
{
    struct ob_gate g;
    struct bcx b = {{0}, 0};
    void *srb[OBANS_MAX_TAGS];
    u8 fake[5];
    u64 done[OBANS_MASK_WORDS];
    five_reads_reset(&g, srb, fake, done);
    CHECK_EQ(done[0], 0x1F);
    ob_gate_drop_srbs(srb, done, bus_reset_cb, &b);
    CHECK_EQ(b.n, 5);
    for (u32 i = 0; i < 5; i++) {
        CHECK(b.got[i] == &fake[i]);
        CHECK(srb[i] == NULL);
    }
    ob_gate_drop_srbs(srb, done, bus_reset_cb, &b); /* a second pass finds nothing */
    CHECK_EQ(b.n, 5);
}

/* a CQE of an aborted tag that the hardware posts late is consumed and ignored: nothing completes, the tag stays held */
TEST(obans_gate_late_completion_of_a_quarantined_tag_completes_nothing)
{
    struct ob_gate g;
    struct rcx c = {{0}, 0};
    void *srb[OBANS_MAX_TAGS];
    u8 fake[5], *cq;
    u64 done[OBANS_MASK_WORDS];
    five_reads_reset(&g, srb, fake, done);
    u64 got[OBANS_MASK_WORDS] = {99};
    u32 spurious;
    ob_gate_reset_done(&g, done, 0, 1000);
    cq = R.a.mem.iocq.va + 16u * R.a.iocq_head; /* the CQE of tag 2, phase 1, success */
    cq[12] = 2;
    cq[14] = 1;
    spurious = R.a.n_spurious;
    CHECK_EQ(obans_isr(&R.a, got), 0);
    CHECK_EQ(got[0], 0);
    CHECK_EQ(R.a.n_spurious, spurious + 1);
    CHECK_EQ(R.a.used[0], 0x1F); /* neither the tag nor its buffer came back early */
    ob_gate_quiet_point(&g, &R.a, ORPHANS, 1000, complete_cb, &c);
    CHECK_EQ(c.n, 5);
}

/* a request that arrives while the aborted tags are quarantined gets a tag no aborted command owns; after the quiet point the lowest tag is free again */
TEST(obans_gate_quarantined_tag_is_not_handed_out_before_the_quiet_point)
{
    struct ob_gate g;
    struct rcx c = {{0}, 0};
    void *srb[OBANS_MAX_TAGS];
    u8 fake[5], st, sense[18], cdb[10];
    u64 done[OBANS_MASK_WORDS];
    five_reads_reset(&g, srb, fake, done);
    u32 tag = 99;
    struct obans_sg sg = {DATA_BASE, 4096};
    ob_gate_reset_done(&g, done, 0, 1000);
    cdb_rw10(cdb, 0x28, 700, 1);
    CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(tag, 5);
    ob_gate_quiet_point(&g, &R.a, ORPHANS, 1000, complete_cb, &c);
    CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(tag, 0);
}

/* StartIo answers BUSY while a reset runs: the gate refuses the core, and leaves in_core clear for the reset's drain */
TEST(obans_gate_enter_is_refused_while_a_reset_runs)
{
    struct ob_gate g;
    memset(&g, 0, sizeof(g));
    CHECK(ob_gate_enter(&g));
    CHECK_EQ(g.in_core, 1);
    ob_gate_leave(&g);
    CHECK_EQ(g.in_core, 0);
    g.resetting = 1;
    CHECK(!ob_gate_enter(&g));
    CHECK_EQ(g.in_core, 0);
}

/* a direct READ and a bounced READ in flight, a reset: only the bounced one's SRB goes back at the reset; the direct one's pages may still be written, so its SRB waits for the quiet point */
TEST(obans_gate_aborted_direct_read_keeps_its_srb_until_the_quiet_point)
{
    struct ob_gate g;
    struct bcx b = {{0}, 0};
    void *srb[OBANS_MAX_TAGS] = {0};
    u8 fake[2], st, sense[18], cdb[10], host[0x2000];
    u32 tag;
    u64 hold[OBANS_MASK_WORDS], drop[OBANS_MASK_WORDS], done[OBANS_MASK_WORDS] = {0};
    struct obans_sg direct = {DATA_BASE, 4096};
    struct obans_sg bounced[2] = {{DATA_BASE + 0x10000, 0x1800}, {DATA_BASE + 0x14000, 0x800}};
    memset(&g, 0, sizeof(g));
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    cdb_rw10(cdb, 0x28, 40, 1);
    CHECK_EQ(rig_scsi(&R, cdb, 10, &direct, 1, rig_va(direct.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(tag, 0);
    srb[0] = &fake[0];
    cdb_rw10(cdb, 0x28, 50, 2);
    CHECK_EQ(rig_scsi(&R, cdb, 10, bounced, 2, host, 0x2000, true, &tag, &st, sense), OBANS_SUBMITTED);
    CHECK_EQ(tag, 1);
    srb[1] = &fake[1];
    CHECK_EQ(obans_reset(&R.a), 0);
    obans_isr(&R.a, done);
    CHECK_EQ(done[0], 3);
    ob_gate_hold_srbs(&R.a, done, hold);
    CHECK_EQ(hold[0], 1);
    for (u32 w = 0; w < OBANS_MASK_WORDS; w++)
        drop[w] = done[w] & ~hold[w];
    ob_gate_drop_srbs(srb, drop, bus_reset_cb, &b);
    CHECK_EQ(b.n, 1);
    CHECK(b.got[0] == &fake[1]);
    CHECK(srb[0] == &fake[0]); /* still the glue's: completed at the quiet point */
    CHECK(srb[1] == NULL);
}

/* a READ the ISR had consumed before the reset is not aborted: the reset reports only the one still in flight, and the finished one completes with its real result */
TEST(obans_gate_read_finished_before_the_reset_is_not_aborted)
{
    u32 tag, hw0;
    u64 done[OBANS_MASK_WORDS] = {0};
    u8 st, sense[18], cdb[10];
    struct obans_sg sg = {DATA_BASE, 4096};
    rig_init(&R, 4096);
    CHECK_EQ(rig_start(&R), 0);
    R.hold = true;
    cdb_rw10(cdb, 0x28, 60, 1);
    CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    hw0 = R.f.last_tag;
    sg.pa += 4096;
    CHECK_EQ(rig_scsi(&R, cdb, 10, &sg, 1, rig_va(sg.pa), 4096, true, &tag, &st, sense), OBANS_SUBMITTED);
    rig_complete(&R, hw0, 0);
    CHECK_EQ(rig_poll(&R, done), 1);
    CHECK_EQ(done[0], 1);
    CHECK_EQ(obans_reset(&R.a), 0);
    CHECK_EQ(obans_isr(&R.a, done), 1);
    CHECK_EQ(done[0], 2); /* tag 1 only */
    CHECK_EQ(obans_complete(&R.a, 0, &st, sense, 18), 0);
    CHECK_EQ(st, OBANS_SC_GOOD);
}

TEST(ob_clock_failure_still_advances)
{
    struct ob_clock c = {1000, 0};
    CHECK_EQ(ob_clock_us(&c, true, 1500, 100), 1500);
    for (int i = 0; i < 3; i++)
        ob_clock_us(&c, false, 0, 100);
    CHECK_EQ(c.last_us, 1800);
    CHECK_EQ(c.fails, 3);
}

TEST(ob_clock_backwards_clamped)
{
    struct ob_clock c = {1000, 0};
    CHECK_EQ(ob_clock_us(&c, true, 900, 100), 1100); /* a counter that went back is a failed read */
    CHECK_EQ(c.fails, 1);
    CHECK_EQ(ob_clock_us(&c, true, 1100, 100), 1100); /* equal is fine */
    CHECK_EQ(c.fails, 1);
}

TEST(ob_wait_max_iters_bounds)
{
    CHECK_EQ(ob_wait_max_iters(20000, 1000), 22);
}

/* a crashed coprocessor: every SRB Windows still waits for, except the ones a reset holds back, is handed to the callback once and forgotten */
TEST(obans_gate_live_srbs_are_the_srbs_out_that_no_reset_holds)
{
    void *srb[OBANS_MAX_TAGS] = {0};
    u8 fake[6];
    u64 held[OBANS_MASK_WORDS] = {0}, live[OBANS_MASK_WORDS] = {~0ull, ~0ull, ~0ull, ~0ull};
    struct bcx b = {{0}, 0};
    static const u32 at[6] = {0, 63, 64, 128, 200, 252};
    for (u32 i = 0; i < 6; i++)
        srb[at[i]] = &fake[i];
    OBANS_M_SET(held, 63); /* held for the quiet point of an earlier reset */
    ob_gate_live_srbs(srb, held, live);
    for (u32 t = 0; t < OBANS_MAX_TAGS; t++) {
        bool want = t == 0 || t == 64 || t == 128 || t == 200 || t == 252;
        CHECK_EQ(OBANS_M_TEST(live, t), want ? 1u : 0u);
    }
    ob_gate_drop_srbs(srb, live, bus_reset_cb, &b);
    CHECK_EQ(b.n, 5);
    CHECK(b.got[0] == &fake[0]);
    CHECK(b.got[4] == &fake[5]);
    CHECK(srb[63] == &fake[1]); /* the held one is still the glue's: completed at its quiet point */
    CHECK(srb[64] == NULL && srb[252] == NULL);
    ob_gate_live_srbs(srb, held, live); /* nothing left but the held one */
    CHECK(!ob_mask_any(live));
}
