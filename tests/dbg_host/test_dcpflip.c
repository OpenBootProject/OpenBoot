/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* test_dcpflip.c: dcp_flip_core.c, the pure half of display stage 2B (dcp_flip.h): the hypercall's argument checks, the slot
 * table and the asynchronous swap machine, including the rule that a refused swap never leaves the panel on a half-made swap.
 * Panel numbers are the M5 Pro's (3456 x 2234, stride 13824, the GOP IOVA dcp_zc took on HW: 0x10010000000). */
#include <string.h>
#include "dbg_test.h"
#include "dcp_flip.h"
#include "dart_range.h"

#define W 3456u
#define H 2234u
#define STRIDE 13824u
#define GOP_IOVA 0x10010000000ull
#define PA0 0x10800000000ull
#define FB_SIZE (1888ull * 0x4000) /* 3456 * 4 * 2234 rounded up to 16 KiB pages, with room */
#define RC_REFUSED 0xe00002bcu       /* what the dispatcher answers for any handler failure (recon-piboot-swap Q3.1) */

static struct dcpf f;

static void setup(void)
{
    dcpf_init(&f, GOP_IOVA, W, H, STRIDE);
}

static void map(u32 slot, u64 pa)
{
    u64 iova;
    u32 pages;

    CHECK_EQ(dcpf_map_check(&f, slot, pa, FB_SIZE, &iova, &pages), DCPF_OK);
    CHECK_EQ(iova, dcpf_slot_iova(slot));
    CHECK_EQ(pages, FB_SIZE / 0x4000);
    dcpf_map_done(&f, slot, pa, FB_SIZE);
}

static u64 x3_of(u32 w, u32 h, u32 fmt)
{
    return (u64)w | ((u64)h << 16) | ((u64)fmt << 32);
}

/* a decoded full-panel BGRA swap of slot s, submitted: returns its seq */
static u32 submit(u32 s, u64 now)
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u8 slot;
    u32 seq = 0;

    CHECK_EQ(dcpf_swap_decode(&f, s, x3_of(W, H, DCPF_FMT_BGRA), STRIDE, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(dcpf_submit(&f, &l, slot, now, &seq, &act), DCPF_OK);
    CHECK_EQ(act, DCPF_ACT_BEGIN);
    return seq;
}

TEST(init_shows_the_gop_and_probe_reports_the_panel)
{
    u64 out[6];

    setup();
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
    dcpf_probe(&f, true, out);
    CHECK_EQ(out[0], DCPF_CAP_SWAP | DCPF_CAP_IRQ | DCPF_CAP_GATE_SUB | DCPF_CAP_TIMES | DCPF_CAP_GONE);
    CHECK_EQ(out[1], DCPF_SLOTS);
    CHECK_EQ(out[2], 148);
    CHECK_EQ(out[3], (u64)W | ((u64)H << 32));
    CHECK_EQ(out[4], STRIDE);
    CHECK_EQ(out[5], DCPF_VERSION); /* refresh 0: EL2 did not change the boot mode */
    dcpf_probe(&f, false, out);
    CHECK_EQ(out[0], 0); /* no live session: no swap capability */
}

TEST(probe_reports_the_refresh_el2_set_above_the_version)
{
    u64 out[6];

    setup();
    f.hz = 120;
    dcpf_probe(&f, true, out);
    CHECK_EQ(out[5] & 0xffffu, DCPF_VERSION);
    CHECK_EQ(out[5] >> 16, 120);
}

TEST(slot_iovas_sit_above_the_gop_window_one_leaf_table_each)
{
    CHECK_EQ(dcpf_slot_iova(0), 0x10020000000ull);
    CHECK_EQ(dcpf_slot_iova(1), 0x10024000000ull);
    CHECK_EQ(dcpf_slot_iova(7), 0x1003c000000ull);
    CHECK((dcpf_slot_iova(3) & ((64ull << 20) - 1)) == 0);
    CHECK(dcpf_slot_iova(DCPF_SLOTS - 1) + DCPF_SLOT_SPAN <= 0x10040000000ull);
}

TEST(map_check_refuses_bad_slots_alignment_sizes_and_a_mapped_slot)
{
    u64 iova = 0;
    u32 pages = 0;

    setup();
    CHECK_EQ(dcpf_map_check(&f, DCPF_SLOTS, PA0, FB_SIZE, &iova, &pages), DCPF_E_INVALID);
    CHECK_EQ(dcpf_map_check(&f, 0, PA0 + 0x1000, FB_SIZE, &iova, &pages), DCPF_E_INVALID);
    CHECK_EQ(dcpf_map_check(&f, 0, PA0, FB_SIZE + 0x1000, &iova, &pages), DCPF_E_INVALID);
    CHECK_EQ(dcpf_map_check(&f, 0, PA0, 0, &iova, &pages), DCPF_E_INVALID);
    CHECK_EQ(dcpf_map_check(&f, 0, PA0, 4097ull * 0x4000, &iova, &pages), DCPF_E_INVALID);
    CHECK_EQ(dcpf_map_check(&f, 0, ~0ull & ~0x3fffull, 0x8000, &iova, &pages), DCPF_E_INVALID); /* wraps */
    CHECK_EQ(dcpf_map_check(&f, 0, PA0, 4096ull * 0x4000, &iova, &pages), DCPF_OK);
    map(0, PA0);
    CHECK_EQ(dcpf_map_check(&f, 0, PA0, FB_SIZE, &iova, &pages), DCPF_E_BUSY);
}

TEST(swap_decode_takes_only_a_mapped_full_panel_bgra_surface)
{
    struct dcpf_layer l;
    u8 slot = 0;
    u64 full_rect = (u64)W << 32 | (u64)H << 48;

    setup();
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE, 0, 0, &l, &slot), DCPF_E_INVALID); /* not mapped */
    map(0, PA0);
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(slot, 0);
    CHECK_EQ(l.iova, dcpf_slot_iova(0));
    CHECK_EQ(l.stride, STRIDE);
    CHECK_EQ(l.dst.w, W);
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE, full_rect, full_rect, &l, &slot), DCPF_OK); /* explicit whole rects */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 9), STRIDE, 0, 0, &l, &slot), DCPF_E_INVALID);  /* w30r: not in v1 */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(1920, 1080, 2), 7680, 0, 0, &l, &slot), DCPF_E_INVALID); /* not the panel */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), W * 4 - 64, 0, 0, &l, &slot), DCPF_E_INVALID); /* stride short */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE + 4, 0, 0, &l, &slot), DCPF_E_INVALID); /* not 64-aligned */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE * 2, 0, 0, &l, &slot), DCPF_E_INVALID); /* past the mapping */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE, 1, 0, &l, &slot), DCPF_E_INVALID);  /* an offset src */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE, 0, (u64)W << 32 | (u64)(H / 2) << 48, &l, &slot), DCPF_E_INVALID);
    CHECK_EQ(dcpf_swap_decode(&f, 9, x3_of(W, H, 2), STRIDE, 0, 0, &l, &slot), DCPF_E_INVALID);
    /* the GOP slot carries the boot framebuffer's own layer whatever the rest says */
    CHECK_EQ(dcpf_swap_decode(&f, DCPF_SLOT_GOP, 0, 0, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(slot, DCPF_SLOT_GOP);
    CHECK_EQ(l.iova, GOP_IOVA);
    CHECK_EQ(l.fmt, DCPF_FMT_BGRA);
}

TEST(a_swap_runs_begin_layer_end_and_puts_its_slot_on_screen)
{
    u64 out[6];
    u32 seq;

    setup();
    map(1, PA0);
    f.irq_on = true;
    seq = submit(1, 1000);
    CHECK_EQ(seq, 1);
    CHECK_EQ(f.st, DCPF_ST_BUSY);
    CHECK_EQ(dcpf_reply(&f, 0, 6, 3000), DCPF_ACT_LAYER);
    CHECK_EQ(f.swap_id, 6);
    CHECK_EQ(dcpf_act_layer(&f)->iova, dcpf_slot_iova(1));
    CHECK_EQ(dcpf_reply(&f, 0, 0, 5000), DCPF_ACT_END);
    CHECK(!dcpf_take_raise(&f));
    CHECK_EQ(dcpf_reply(&f, 0, 0, 8000), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.shown, 1);
    CHECK(dcpf_take_raise(&f));
    CHECK(!dcpf_take_raise(&f)); /* one edge per finished swap */
    dcpf_status(&f, DCPF_EV_SWAP_DONE, out);
    CHECK_EQ(out[0], 1);
    CHECK_EQ(out[1], 1);
    CHECK_EQ(out[2] & 0xff, DCPF_ST_IDLE);
    CHECK_EQ(out[3], 8000);
    CHECK_EQ(out[4] & 0xffffffffu, 1);
    CHECK_EQ(out[5], DCPF_EV_SWAP_DONE);
    dcpf_status(&f, 0, out);
    CHECK_EQ(out[5], 0); /* cleared by the previous call */
}

TEST(one_swap_in_flight_a_second_is_busy)
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u8 slot;
    u32 seq = 0;

    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    submit(0, 0);
    CHECK_EQ(dcpf_swap_decode(&f, 1, x3_of(W, H, 2), STRIDE, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(dcpf_submit(&f, &l, slot, 0, &seq, &act), DCPF_E_BUSY);
    CHECK_EQ(act, DCPF_ACT_NONE);
    CHECK_EQ(f.seq_submitted, 1);
}

TEST(unmap_refuses_the_slot_on_screen_and_the_one_in_flight)
{
    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    submit(0, 0);
    CHECK_EQ(dcpf_unmap_check(&f, 0), DCPF_E_BUSY); /* in flight */
    CHECK_EQ(dcpf_unmap_check(&f, 1), DCPF_OK);
    dcpf_reply(&f, 0, 1, 1);
    dcpf_reply(&f, 0, 0, 2);
    dcpf_reply(&f, 0, 0, 3);
    CHECK_EQ(f.shown, 0);
    CHECK_EQ(dcpf_unmap_check(&f, 0), DCPF_E_BUSY); /* on screen */
    CHECK_EQ(dcpf_unmap_check(&f, 2), DCPF_E_INVALID); /* never mapped */
    CHECK_EQ(dcpf_unmap_check(&f, DCPF_SLOT_GOP), DCPF_E_INVALID); /* the boot framebuffer is never unmapped */
    dcpf_unmap_done(&f, 1);
    CHECK(!f.slot[1].mapped);
}

/* the first hardware gate's safety rule: whatever step the DCP refuses, the machine ends on the boot framebuffer */
static void refused_at(enum dcpf_step at)
{
    u64 out[6];

    setup();
    map(0, PA0);
    submit(0, 100);
    if (at == DCPF_STEP_BEGIN) {
        CHECK_EQ(dcpf_reply(&f, RC_REFUSED, 0, 200), DCPF_ACT_LAYER); /* R1 first: an open swap is the likely cause */
    } else {
        CHECK_EQ(dcpf_reply(&f, 0, 7, 200), DCPF_ACT_LAYER);
        if (at == DCPF_STEP_LAYER) {
            CHECK_EQ(dcpf_reply(&f, RC_REFUSED, 0, 300), DCPF_ACT_LAYER);
        } else {
            CHECK_EQ(dcpf_reply(&f, 0, 0, 300), DCPF_ACT_END);
            CHECK_EQ(dcpf_reply(&f, RC_REFUSED, 0, 400), DCPF_ACT_LAYER);
        }
    }
    CHECK_EQ(f.phase, DCPF_PH_R1);
    CHECK_EQ(dcpf_act_layer(&f)->iova, GOP_IOVA); /* the recovery layer is the boot framebuffer */
    CHECK_EQ(f.last_err >> 28, DCPF_PH_SWAP);
    CHECK_EQ((f.last_err >> 24) & 0xf, at);
    CHECK_EQ(f.last_err & 0xffff, RC_REFUSED & 0xffff);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 500), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 600), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
    CHECK_EQ(f.n_fail, 1);
    CHECK_EQ(f.n_recovered, 1);
    dcpf_status(&f, ~0ull, out);
    CHECK_EQ(out[1], 1); /* the swap finished (as failed) */
    CHECK_EQ(out[5], DCPF_EV_SWAP_FAIL);
    CHECK_EQ(out[4] & 0xffffffffu, DCPF_SLOT_GOP);
}

TEST(a_refused_begin_ends_on_the_gop)
{
    refused_at(DCPF_STEP_BEGIN);
}

TEST(a_refused_layer_ends_on_the_gop)
{
    refused_at(DCPF_STEP_LAYER);
}

TEST(a_refused_end_ends_on_the_gop)
{
    refused_at(DCPF_STEP_END);
}

TEST(a_refused_recovery_layer_runs_a_whole_swap_to_the_gop)
{
    setup();
    map(0, PA0);
    submit(0, 0);
    dcpf_reply(&f, 0, 1, 1);
    CHECK_EQ(dcpf_reply(&f, RC_REFUSED, 0, 2), DCPF_ACT_LAYER); /* R1 */
    CHECK_EQ(dcpf_reply(&f, 0x8000000au, 0, 3), DCPF_ACT_BEGIN); /* R1 refused: no swap open, so R2 */
    CHECK_EQ(f.phase, DCPF_PH_R2);
    CHECK_EQ(dcpf_reply(&f, 0, 2, 4), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_act_layer(&f)->iova, GOP_IOVA);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 5), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 6), DCPF_ACT_NONE);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
    CHECK_EQ(f.events, DCPF_EV_SWAP_FAIL);
    /* the service lives on: the next swap starts normally */
    CHECK_EQ(submit(0, 7), 2);
}

TEST(a_refusal_inside_r2_ends_the_service_and_nothing_more_is_posted)
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u8 slot;
    u32 seq;

    setup();
    map(0, PA0);
    f.irq_on = true;
    submit(0, 0);
    dcpf_reply(&f, RC_REFUSED, 0, 1);                           /* R1 */
    dcpf_reply(&f, RC_REFUSED, 0, 2);                           /* R2 */
    CHECK_EQ(dcpf_reply(&f, RC_REFUSED, 0, 3), DCPF_ACT_NONE); /* R2's begin refused */
    CHECK_EQ(f.st, DCPF_ST_DEAD);
    CHECK(f.events & DCPF_EV_DEAD);
    CHECK(dcpf_take_raise(&f));
    CHECK_EQ(dcpf_reply(&f, 0, 0, 4), DCPF_ACT_NONE); /* a late reply moves nothing */
    CHECK_EQ(dcpf_swap_decode(&f, 0, x3_of(W, H, 2), STRIDE, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(dcpf_submit(&f, &l, slot, 5, &seq, &act), DCPF_E_NO_SESSION);
    CHECK_EQ(act, DCPF_ACT_NONE);
}

TEST(a_step_without_its_reply_times_out_into_dead)
{
    setup();
    map(0, PA0);
    submit(0, 1000);
    CHECK(!dcpf_timeout(&f, 1000 + DCPF_STEP_TIMEOUT_US - 1));
    dcpf_reply(&f, 0, 1, 2000); /* each step restarts the clock */
    CHECK(!dcpf_timeout(&f, 1000 + DCPF_STEP_TIMEOUT_US + 10));
    CHECK(dcpf_timeout(&f, 2000 + DCPF_STEP_TIMEOUT_US));
    CHECK_EQ(f.st, DCPF_ST_DEAD);
    CHECK_EQ(f.last_err & 0xffff, DCPF_CODE_TIMEOUT);
    CHECK_EQ((f.last_err >> 24) & 0xf, DCPF_STEP_LAYER);
    CHECK(!dcpf_timeout(&f, ~0ull)); /* once */
    CHECK_EQ(f.shown, DCPF_SLOT_GOP); /* nothing was committed */
}

TEST(an_idle_machine_never_times_out_and_a_fault_is_dead_once)
{
    setup();
    CHECK(!dcpf_timeout(&f, ~0ull));
    dcpf_fault(&f, true);
    CHECK_EQ(f.st, DCPF_ST_DEAD);
    CHECK_EQ(f.last_err & 0xffff, DCPF_CODE_CRASH);
    dcpf_fault(&f, false);
    CHECK_EQ(f.last_err & 0xffff, DCPF_CODE_CRASH); /* the first cause stays */
}

TEST(no_interrupt_while_irq_is_off)
{
    setup();
    map(0, PA0);
    submit(0, 0);
    dcpf_reply(&f, 0, 1, 1);
    dcpf_reply(&f, 0, 0, 2);
    dcpf_reply(&f, 0, 0, 3);
    CHECK(!dcpf_take_raise(&f));
    f.irq_on = true;
    CHECK(!dcpf_take_raise(&f)); /* an event while off is not raised later */
    CHECK_EQ(f.events, DCPF_EV_SWAP_DONE);
}

TEST(flipping_between_two_primaries_alternates_the_screen)
{
    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    for (u32 i = 0; i < 6; i++) {
        submit(i & 1, i * 10);
        dcpf_reply(&f, 0, 10 + i, i * 10 + 1);
        dcpf_reply(&f, 0, 0, i * 10 + 2);
        CHECK_EQ(dcpf_reply(&f, 0, 0, i * 10 + 3), DCPF_ACT_NONE);
        CHECK_EQ(f.shown, i & 1);
        CHECK_EQ(dcpf_unmap_check(&f, (i & 1) ^ 1), DCPF_OK); /* the one off screen may go */
    }
    CHECK_EQ(f.n_ok, 6);
    CHECK_EQ(f.seq_done, 6);
}

/* ---- the fast path (OB_DCP_FLIP_FAST, DISPLAY.md 10.8) ---- */

/* a pipelined swap of slot s, all three commands posted: returns its seq */
static u32 submit_piped(u32 s, u64 now)
{
    u32 seq;

    dcpf_set_fast(&f, true);
    seq = submit(s, now);
    CHECK(dcpf_piped(&f));
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_BEGIN);
    CHECK_EQ(dcpf_pipe_posted(&f), 0);
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_act_layer(&f)->iova, s == DCPF_SLOT_GOP ? GOP_IOVA : dcpf_slot_iova(s));
    CHECK_EQ(dcpf_pipe_posted(&f), 1);
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_END);
    CHECK_EQ(dcpf_pipe_posted(&f), 2);
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_NONE);
    return seq;
}

TEST(fast_a_pipelined_swap_posts_all_three_and_commits_on_the_last_reply)
{
    u64 out[6];

    setup();
    map(1, PA0);
    f.irq_on = true;
    CHECK_EQ(submit_piped(1, 1000), 1);
    CHECK_EQ(dcpf_reply(&f, 0, 6, 1500), DCPF_ACT_NONE); /* the chained entry ignores a pipelined swap */
    CHECK_EQ(f.st, DCPF_ST_BUSY);
    CHECK_EQ(dcpf_pipe_reply(&f, 0, 0, 2000), DCPF_ACT_NONE);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 2100), DCPF_ACT_NONE);
    CHECK(!dcpf_take_raise(&f));
    CHECK_EQ(f.shown, DCPF_SLOT_GOP); /* nothing is on screen before swap_end's reply */
    CHECK_EQ(dcpf_pipe_reply(&f, 2, 0, 2200), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.shown, 1);
    CHECK_EQ(f.n_piped, 1);
    CHECK(!dcpf_piped(&f));
    CHECK(dcpf_take_raise(&f));
    CHECK(!dcpf_take_raise(&f));
    dcpf_status(&f, ~0ull, out);
    CHECK_EQ(out[1], 1);
    CHECK_EQ(out[3], 2200);
    CHECK_EQ(out[5], DCPF_EV_SWAP_DONE);
    CHECK(out[2] & DCPF_ST_F_PIPE);
    CHECK_EQ((u32)(out[2] >> 8), 0); /* the guest's u32 err field stays clean */
    dcpf_probe(&f, true, out);
    CHECK_EQ(out[0], DCPF_CAP_SWAP | DCPF_CAP_IRQ | DCPF_CAP_PIPE | DCPF_CAP_GATE_SUB | DCPF_CAP_TIMES | DCPF_CAP_GONE);
    f.dcpirq = true;
    dcpf_probe(&f, true, out);
    CHECK(out[0] & DCPF_CAP_DCPIRQ);
}

TEST(fast_replies_out_of_order_or_twice_commit_once)
{
    setup();
    map(0, PA0);
    submit_piped(0, 0);
    CHECK_EQ(dcpf_pipe_reply(&f, 2, 0, 1), DCPF_ACT_NONE);
    CHECK_EQ(dcpf_pipe_reply(&f, 2, 0, 2), DCPF_ACT_NONE); /* a duplicate */
    CHECK_EQ(dcpf_pipe_reply(&f, 7, 0, 2), DCPF_ACT_NONE); /* no such command */
    CHECK_EQ(f.st, DCPF_ST_BUSY);
    CHECK_EQ(dcpf_pipe_reply(&f, 0, 0, 3), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_BUSY);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 4), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.n_ok, 1);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 5), DCPF_ACT_NONE); /* late: nothing moves */
    CHECK_EQ(f.n_ok, 1);
}

TEST(fast_a_full_mailbox_posts_the_rest_later_and_a_reply_cannot_commit_early)
{
    setup();
    map(0, PA0);
    dcpf_set_fast(&f, true);
    submit(0, 0);
    CHECK_EQ(dcpf_pipe_posted(&f), 0); /* only begin went out */
    CHECK_EQ(dcpf_pipe_reply(&f, 0, 0, 10), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_BUSY);
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 11), DCPF_ACT_NONE); /* not posted yet: ignored */
    dcpf_pipe_posted(&f);
    dcpf_pipe_posted(&f);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 12), DCPF_ACT_NONE);
    CHECK_EQ(dcpf_pipe_reply(&f, 2, 0, 13), DCPF_ACT_NONE);
    CHECK_EQ(f.shown, 0);
}

/* the safety rule of 7.5 on the fast path: a refusal at any index waits for every posted reply, then recovers chained via R1 to
 * the boot framebuffer, and pipelining stays off for the boot */
static void fast_refused_at(u32 idx)
{
    u64 out[6];

    setup();
    map(0, PA0);
    submit_piped(0, 100);
    for (u32 i = 0; i < DCPF_PIPE_N; i++) {
        enum dcpf_act a = dcpf_pipe_reply(&f, i, i == idx ? RC_REFUSED : 0, 200 + i);

        CHECK_EQ(a, i == DCPF_PIPE_N - 1 ? DCPF_ACT_LAYER : DCPF_ACT_NONE);
    }
    CHECK(!dcpf_piped(&f));
    CHECK(!f.fast);
    CHECK_EQ(f.phase, DCPF_PH_R1);
    CHECK_EQ(dcpf_act_layer(&f)->iova, GOP_IOVA);
    CHECK_EQ(f.last_err >> 28, DCPF_PH_SWAP);
    CHECK_EQ((f.last_err >> 24) & 0xf, DCPF_STEP_BEGIN + idx);
    CHECK_EQ(f.last_err & 0xffff, RC_REFUSED & 0xffff);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 300), DCPF_ACT_END); /* R1 runs chained */
    CHECK_EQ(dcpf_reply(&f, 0, 0, 400), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
    CHECK_EQ(f.n_fail, 1);
    CHECK_EQ(f.n_recovered, 1);
    dcpf_status(&f, ~0ull, out);
    CHECK_EQ(out[5], DCPF_EV_SWAP_FAIL);
    CHECK(!(out[2] & DCPF_ST_F_PIPE));
    submit(0, 500); /* the next swap is chained */
    CHECK(!dcpf_piped(&f));
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_NONE);
}

TEST(fast_a_refused_begin_ends_on_the_gop)
{
    fast_refused_at(0);
}

TEST(fast_a_refused_layer_ends_on_the_gop)
{
    fast_refused_at(1);
}

TEST(fast_a_refused_end_ends_on_the_gop)
{
    fast_refused_at(2);
}

TEST(fast_a_refusal_stops_the_posting_and_r1_follows_at_once)
{
    setup();
    map(0, PA0);
    dcpf_set_fast(&f, true);
    submit(0, 0);
    dcpf_pipe_posted(&f); /* begin only */
    CHECK_EQ(dcpf_pipe_reply(&f, 0, RC_REFUSED, 1), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_NONE); /* set_layer and end of the refused swap are never posted */
    CHECK_EQ(f.phase, DCPF_PH_R1);
    CHECK_EQ(dcpf_reply(&f, RC_REFUSED, 0, 2), DCPF_ACT_BEGIN); /* R1 refused: R2, as on the chained path */
    CHECK_EQ(f.phase, DCPF_PH_R2);
}

TEST(fast_a_pipelined_step_without_its_reply_times_out_into_dead)
{
    setup();
    map(0, PA0);
    submit_piped(0, 1000);
    dcpf_pipe_reply(&f, 0, 0, 2000);
    CHECK(!dcpf_timeout(&f, 2000 + DCPF_STEP_TIMEOUT_US - 1));
    CHECK(dcpf_timeout(&f, 2000 + DCPF_STEP_TIMEOUT_US));
    CHECK_EQ(f.st, DCPF_ST_DEAD);
    CHECK_EQ((f.last_err >> 24) & 0xf, DCPF_STEP_LAYER); /* the oldest command without its reply */
    CHECK(!dcpf_piped(&f));
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_NONE);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 3000), DCPF_ACT_NONE);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
}

TEST(fast_flipping_two_primaries_pipelined_alternates_the_screen)
{
    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    for (u32 i = 0; i < 6; i++) {
        submit_piped(i & 1, i * 10);
        for (u32 k = 0; k < DCPF_PIPE_N; k++)
            CHECK_EQ(dcpf_pipe_reply(&f, k, 0, i * 10 + 1 + k), DCPF_ACT_NONE);
        CHECK_EQ(f.shown, i & 1);
    }
    CHECK_EQ(f.n_piped, 6);
    CHECK_EQ(f.seq_done, 6);
}

TEST(the_dcp_mailbox_line_is_interrupts_index_2_and_events_decode)
{
    static const u32 m5[8] = {1044, 1043, 1046, 1045, 1048, 1047, 1050, 1049}; /* /arm-io/dcp on the M5 Pro (ADT) */
    struct dcpf_storm st = {0};
    u32 n = 0;

    CHECK_EQ(dcpf_i2a_vector(m5, 8, 4096), 1046);
    CHECK_EQ(dcpf_i2a_vector(m5, 2, 4096), 0);
    CHECK_EQ(dcpf_i2a_vector(NULL, 8, 4096), 0);
    CHECK_EQ(dcpf_i2a_vector(m5, 8, 1000), 0); /* not a vector of this AIC */
    CHECK_EQ(dcpf_aic_event_vector(0x00010416u, 4096), 1046);
    CHECK_EQ(dcpf_aic_event_vector(0x01010010u, 4096), 4096 + 16);
    CHECK_EQ(dcpf_aic_event_vector(0x00040001u, 4096), ~0u); /* an IPI */
    CHECK_EQ(dcpf_aic_event_vector(0, 4096), ~0u);
    for (u32 i = 0; i < DCPF_IRQ_STORM_MAX; i++)
        n += dcpf_storm_take(&st, 100 + i);
    CHECK_EQ(n, 0);
    CHECK(dcpf_storm_take(&st, 300)); /* one more inside the window */
    CHECK(!dcpf_storm_take(&st, 100 + DCPF_IRQ_STORM_WINDOW_US)); /* a new window */
}

/* probe V1: a 120 Hz pulse on 984 (high 1 ms each frame), a 60 Hz square on 1000, 1046 stuck high, 990 never */
TEST(v1_names_the_vector_that_toggles_at_the_refresh)
{
    static struct dcpv1 p;
    u32 w[DCPV1_WORDS];

    dcpv1_init(&p);
    for (u64 t = 0; t < 250000; t += 5) {
        bool a = (t % 8333) < 1000, b = (t % 16667) < 8333;

        w[0] = a ? BIT(984 - 960) : 0;
        w[1] = b ? BIT(1000 - 992) : 0;
        w[2] = BIT(1046 - 1024);
        dcpv1_feed(&p, w, t);
    }
    for (u32 i = 0; i < DCPV1_NVEC; i++) {
        const struct dcpv1_vec *v = &p.v[i];

        CHECK_EQ(v->vector, dcpv1_vectors[i]);
        if (v->vector == 984) {
            CHECK_EQ(v->rises, 30); /* frames at k x 8333 us, k = 1..30; the one at 0 is high from the first sample, not a rise */
            CHECK(dcpv1_period_us(v) >= 8330 && dcpv1_period_us(v) <= 8336);
            CHECK_EQ(dcpv1_match_hz(v), 120);
        } else if (v->vector == 1000) {
            CHECK_EQ(dcpv1_match_hz(v), 60);
        } else if (v->vector == 1046) {
            CHECK_EQ(v->rises, 0);
            CHECK_EQ(v->high, p.samples);
            CHECK_EQ(dcpv1_match_hz(v), 0);
        } else {
            CHECK_EQ(v->rises, 0);
            CHECK_EQ(v->high, 0);
        }
    }
    CHECK_EQ(p.samples, 50000);
}

/* ---- the per-swap measure (DISPLAY.md 10.12) ---- */

TEST(meas_records_latency_replies_polls_and_the_finishing_source)
{
    static struct dcpf_meas m;
    struct dcpf_swap_rec r;
    char line[320];

    setup();
    memset(&m, 0, sizeof m);
    map(1, PA0);
    submit_piped(1, 1000);
    dcpf_meas_submit(&m, &f);
    CHECK(m.cur.piped);
    dcpf_meas_poll(&m, DCPF_SRC_HVC);
    CHECK_EQ(dcpf_pipe_reply(&f, 0, 0, 2000), DCPF_ACT_NONE);
    CHECK(!dcpf_meas_after(&m, &f, DCPF_SRC_HVC));
    dcpf_meas_take(&m, 1, 0);
    dcpf_meas_poll(&m, DCPF_SRC_IRQ);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 3000), DCPF_ACT_NONE);
    CHECK(!dcpf_meas_after(&m, &f, DCPF_SRC_IRQ));
    dcpf_meas_poll(&m, DCPF_SRC_TICK);
    dcpf_meas_take(&m, 0, 2);
    dcpf_meas_poll(&m, DCPF_SRC_IRQ);
    CHECK_EQ(dcpf_pipe_reply(&f, 2, 0, 4500), DCPF_ACT_NONE);
    CHECK(dcpf_meas_after(&m, &f, DCPF_SRC_IRQ));
    CHECK(!dcpf_meas_after(&m, &f, DCPF_SRC_TICK)); /* closed once */
    dcpf_meas_poll(&m, DCPF_SRC_TICK);              /* no swap in flight: not counted */
    CHECK(dcpf_meas_pop(&m, &r));
    CHECK(!dcpf_meas_pop(&m, &r) || r.seq == 1);
    CHECK_EQ(r.seq, 1);
    CHECK(r.ok);
    CHECK_EQ(r.lat_us, 3500);
    CHECK_EQ(r.rep_us[0], 1000);
    CHECK_EQ(r.rep_us[1], 2000);
    CHECK_EQ(r.rep_us[2], 3500);
    CHECK_EQ(r.polls[DCPF_SRC_HVC], 1);
    CHECK_EQ(r.polls[DCPF_SRC_IRQ], 2);
    CHECK_EQ(r.polls[DCPF_SRC_TICK], 1);
    CHECK_EQ(r.takes, 1);
    CHECK_EQ(r.parked, 2);
    CHECK_EQ(r.src, DCPF_SRC_IRQ);
    CHECK(r.x3 & DCPF_ST_F_PIPE);
    CHECK_EQ(m.hist[1], 1); /* 3.5 ms: < 4 ms */
    CHECK_EQ(m.by_src[DCPF_SRC_IRQ], 1);
    CHECK(dcpf_meas_fmt(line, sizeof line, &r) > 0);
    CHECK(strstr(line, "swap 1 ok lat 3500 us by irq, replies 1000/2000/3500 us, polls hvc 1 tick 1 irq 2, irq takes 1 parked 2") != NULL);
    CHECK(strstr(line, "pipe 1 dcpirq 0") != NULL);
    CHECK(dcpf_meas_sum_fmt(line, sizeof line, &m, &f, true) > 0);
    CHECK(strstr(line, "swaps 1 ok 1 mean 3500 us max 3500 us, <2ms 0 <4ms 1 ") != NULL);
}

TEST(meas_lines_stop_after_the_first_swaps_and_a_refusal_is_not_ok)
{
    static struct dcpf_meas m;
    struct dcpf_swap_rec r;
    u32 got = 0;

    setup();
    memset(&m, 0, sizeof m);
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    for (u32 i = 0; i < DCPF_MEAS_LINES + 4; i++) {
        submit_piped(i & 1, i * 20000ull);
        dcpf_meas_submit(&m, &f);
        for (u32 k = 0; k < DCPF_PIPE_N; k++)
            dcpf_pipe_reply(&f, k, 0, i * 20000ull + 9000 + k);
        CHECK(dcpf_meas_after(&m, &f, DCPF_SRC_TICK));
        while (dcpf_meas_pop(&m, &r))
            got++;
    }
    CHECK_EQ(got, DCPF_MEAS_LINES);
    CHECK_EQ(m.n, DCPF_MEAS_LINES + 4);
    CHECK_EQ(m.hist[3], DCPF_MEAS_LINES + 4); /* 9 ms: one 120 Hz frame missed */
    CHECK_EQ(dcpf_lat_bucket(8332), 2);
    CHECK_EQ(dcpf_lat_bucket(8333), 3);
    CHECK_EQ(dcpf_lat_bucket(16667), 4);
    /* a refused set_layer: the swap ends recovered (GOP on screen), the record says FAIL and the histogram leaves it out */
    submit_piped(1, 10000000);
    dcpf_meas_submit(&m, &f);
    dcpf_pipe_reply(&f, 0, 0, 10001000);
    dcpf_pipe_reply(&f, 1, RC_REFUSED, 10002000);
    CHECK_EQ(dcpf_pipe_reply(&f, 2, 0, 10003000), DCPF_ACT_LAYER);
    CHECK(!dcpf_meas_after(&m, &f, DCPF_SRC_HVC));
    CHECK_EQ(dcpf_reply(&f, 0, 0, 10004000), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 10005000), DCPF_ACT_NONE);
    CHECK(dcpf_meas_after(&m, &f, DCPF_SRC_HVC));
    CHECK(!m.cur.ok);
    CHECK_EQ(m.n, DCPF_MEAS_LINES + 5);
    CHECK_EQ(m.hist[3], DCPF_MEAS_LINES + 4);
}

/* a lost transport with a live DCP (DISPLAY.md 10.12): the swap in flight takes the GOP back through R1, then R2, then DEAD */
TEST(resync_recovers_the_swap_in_flight_to_the_gop)
{
    u64 out[6];

    setup();
    map(1, PA0);
    CHECK_EQ(dcpf_resync(&f, DCPF_CODE_TRANSPORT, 10), DCPF_ACT_NONE); /* idle: nothing changes */
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.n_resync, 0);
    submit_piped(1, 1000);
    CHECK_EQ(dcpf_pipe_reply(&f, 0, 0, 2000), DCPF_ACT_NONE);
    f.why = 6;
    CHECK_EQ(dcpf_resync(&f, DCPF_CODE_TRANSPORT, 3000), DCPF_ACT_LAYER);
    CHECK_EQ(f.phase, DCPF_PH_R1);
    CHECK(!dcpf_piped(&f));
    CHECK(!f.fast);
    CHECK_EQ(f.last_err, DCPF_ERR(DCPF_PH_SWAP, DCPF_STEP_LAYER, DCPF_CODE_TRANSPORT)); /* s6's err 0x0200fffe */
    CHECK_EQ(dcpf_act_layer(&f)->iova, GOP_IOVA);
    dcpf_status(&f, 0, out);
    CHECK_EQ((out[2] >> DCPF_ST_WHY_SHIFT) & 0xff, 6);
    CHECK_EQ(out[2] & DCPF_ST_F_PIPE, 0);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 4000), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 5000), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
    CHECK_EQ(f.n_resync, 1);
    /* the next swap is chained; a resync in R1 goes to R2, one in R2 ends the service */
    submit(1, 6000);
    CHECK(!dcpf_piped(&f));
    CHECK_EQ(dcpf_resync(&f, DCPF_CODE_TIMEOUT, 7000), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_resync(&f, DCPF_CODE_TIMEOUT, 8000), DCPF_ACT_BEGIN);
    CHECK_EQ(f.phase, DCPF_PH_R2);
    CHECK_EQ(dcpf_resync(&f, DCPF_CODE_TIMEOUT, 9000), DCPF_ACT_NONE);
    CHECK_EQ(f.st, DCPF_ST_DEAD);
}

/* ---- 077: the latch gate (DISPLAY.md 10.16) ---- */

/* a chained swap of slot s submitted at t and answered at t + 300 / 500 / 700 (the HW replies of 073: 0.4-1 ms) */
static u32 swap_chained(u32 s, u64 t)
{
    u32 seq = submit(s, t);

    CHECK_EQ(dcpf_reply(&f, 0, seq, t + 300), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_reply(&f, 0, 0, t + 500), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, t + 700), DCPF_ACT_NONE);
    return seq;
}

TEST(gate_keeps_a_committed_swap_busy_until_one_period_after_its_reply)
{
    struct dcpf_layer l;
    enum dcpf_act act;
    u64 out[6];
    u8 slot;
    u32 seq = 0;

    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    f.irq_on = true;
    CHECK_EQ(dcpf_period_us(120), 8333);
    CHECK_EQ(dcpf_period_us(0), 16667);
    CHECK_EQ(dcpf_set_gate(&f, DCPF_GATE_MAX_US + 1), DCPF_E_INVALID);
    CHECK_EQ(dcpf_set_gate(&f, 8333), DCPF_OK);
    dcpf_probe(&f, true, out);
    CHECK(out[0] & DCPF_CAP_LATCH);
    swap_chained(0, 1000);
    CHECK_EQ(f.st, DCPF_ST_BUSY); /* committed at 1700, latched by 10033 */
    CHECK_EQ(f.shown, 0);
    CHECK(!dcpf_take_raise(&f));
    dcpf_status(&f, 0, out);
    CHECK_EQ(out[1], 0);                    /* displayed seq: not yet */
    CHECK_EQ(out[4] >> 32, 1);              /* committed seq */
    CHECK_EQ(out[4] & 0xffffffffu, 0);      /* the slot of the commit */
    CHECK(out[2] & DCPF_ST_F_LATCH);
    CHECK_EQ(out[5], 0);
    CHECK_EQ(dcpf_swap_decode(&f, 1, x3_of(W, H, DCPF_FMT_BGRA), STRIDE, 0, 0, &l, &slot), DCPF_OK);
    CHECK_EQ(dcpf_submit(&f, &l, slot, 5000, &seq, &act), DCPF_E_BUSY); /* the next swap cannot reach the DCP inside the gate */
    CHECK_EQ(dcpf_unmap_check(&f, 0), DCPF_E_BUSY);
    CHECK(!dcpf_timeout(&f, 1700 + DCPF_STEP_TIMEOUT_US + 1) || 0); /* a latching swap never times out */
    CHECK_EQ(f.st, DCPF_ST_BUSY);
    CHECK_EQ(dcpf_resync(&f, DCPF_CODE_TRANSPORT, 9000), DCPF_ACT_NONE); /* nothing at the DCP: nothing to recover */
    CHECK_EQ(f.n_resync, 0);
    CHECK(!dcpf_latch_poll(&f, 10032));
    CHECK(dcpf_latch_poll(&f, 10100));
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK(dcpf_take_raise(&f));
    dcpf_status(&f, DCPF_EV_SWAP_DONE, out);
    CHECK_EQ(out[1], 1);
    CHECK_EQ(out[3], 10100);
    CHECK_EQ(out[5], DCPF_EV_SWAP_DONE);
    CHECK_EQ(f.late_max, 67);
    CHECK(!dcpf_latch_poll(&f, 20000)); /* once */
    /* the slot that left the screen is free again; the one on screen is not */
    swap_chained(1, 11000);
    CHECK_EQ(dcpf_unmap_check(&f, 0), DCPF_E_BUSY); /* the panel may scan slot 0 until the latch */
    CHECK(dcpf_latch_poll(&f, 11700 + 8333));
    CHECK_EQ(dcpf_unmap_check(&f, 0), DCPF_OK);
    CHECK_EQ(dcpf_unmap_check(&f, 1), DCPF_E_BUSY);
}

TEST(gate_also_holds_a_recovered_swap_and_the_meas_latency_is_the_reply)
{
    struct dcpf_meas m = {0};
    struct dcpf_swap_rec r;

    setup();
    map(1, PA0);
    CHECK_EQ(dcpf_set_gate(&f, 8333), DCPF_OK);
    submit(1, 1000);
    dcpf_meas_submit(&m, &f);
    CHECK_EQ(dcpf_reply(&f, RC_REFUSED, 0, 1300), DCPF_ACT_LAYER); /* R1 */
    CHECK_EQ(dcpf_reply(&f, 0, 0, 1500), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 1800), DCPF_ACT_NONE);
    CHECK(f.latching);
    CHECK(!dcpf_meas_after(&m, &f, DCPF_SRC_TICK)); /* not finished */
    CHECK(dcpf_latch_poll(&f, 1800 + 8333));
    CHECK(f.events & DCPF_EV_SWAP_FAIL);
    CHECK_EQ(f.shown, DCPF_SLOT_GOP);
    setup();
    map(1, PA0);
    CHECK_EQ(dcpf_set_gate(&f, 8333), DCPF_OK);
    submit(1, 1000);
    dcpf_meas_submit(&m, &f);
    dcpf_reply(&f, 0, 1, 1300);
    dcpf_reply(&f, 0, 0, 1500);
    dcpf_reply(&f, 0, 0, 1700);
    CHECK(dcpf_latch_poll(&f, 12000));
    CHECK(dcpf_meas_after(&m, &f, DCPF_SRC_TICK));
    CHECK(dcpf_meas_pop(&m, &r));
    CHECK(r.ok);
    CHECK_EQ(r.lat_us, 700);
}

TEST(gate_a_pipelined_swap_latches_too)
{
    setup();
    map(1, PA0);
    dcpf_set_fast(&f, true);
    CHECK_EQ(dcpf_set_gate(&f, 8333), DCPF_OK);
    submit_piped(1, 1000);
    CHECK_EQ(dcpf_pipe_reply(&f, 0, 0, 1300), DCPF_ACT_NONE);
    CHECK_EQ(dcpf_pipe_reply(&f, 1, 0, 1400), DCPF_ACT_NONE);
    CHECK_EQ(dcpf_pipe_reply(&f, 2, 0, 1500), DCPF_ACT_NONE);
    CHECK(f.latching);
    CHECK(!dcpf_piped(&f));
    CHECK_EQ(dcpf_pipe_next(&f), DCPF_ACT_NONE);
    CHECK(dcpf_latch_poll(&f, 1500 + 8333));
    CHECK_EQ(f.seq_done, 1);
    CHECK_EQ(f.n_piped, 1);
}

/* A FIFO DCP: every commit is queued and each vblank latches the oldest one (one swap per refresh, IOMFB-style). This is the
 * mechanism of the 076 replay. The guest submits as fast as the service lets it (a 100 us poll, far above 120/s). Without the
 * gate (073's contract) the queue grows, and the displayed seq the service reports runs ahead of the frame on the panel. With
 * the gate the queue never holds more than the one swap the next vblank latches, and every swap the service reports done is on
 * the panel at that moment. The panel runs a little slower than 120 Hz (8340 us) at a random phase. */
struct fifo_dcp {
    u32 q[64], qh, qt, latched, max_depth;
    u64 next_vbl;
};

static void dcp_run_to(struct fifo_dcp *d, u64 now, u32 period)
{
    while (d->next_vbl <= now) {
        if (d->qt != d->qh)
            d->latched = d->q[d->qh++ % 64];
        d->next_vbl += period;
    }
}

static void fast_guest(u32 gate, u32 *max_depth, u32 *ahead, u32 *shown_n)
{
    struct fifo_dcp d = {.next_vbl = 3217};
    u64 t;
    u32 step = 0, seq = 0, done_seen = 0;

    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    map(2, PA0 + 2 * FB_SIZE);
    CHECK_EQ(dcpf_set_gate(&f, gate), DCPF_OK);
    *ahead = 0;
    for (t = 1000; t < 1000000; t += 100) {
        dcp_run_to(&d, t, 8340);
        (void)dcpf_latch_poll(&f, t);
        if (f.st == DCPF_ST_IDLE) { /* the guest flips at once whenever it may (every 100 us poll) */
            struct dcpf_layer l;
            enum dcpf_act act;
            u8 slot;

            CHECK_EQ(dcpf_swap_decode(&f, (seq + 1) % 3, x3_of(W, H, DCPF_FMT_BGRA), STRIDE, 0, 0, &l, &slot), DCPF_OK);
            CHECK_EQ(dcpf_submit(&f, &l, slot, t, &seq, &act), DCPF_OK);
            step = 0;
        } else if (f.st == DCPF_ST_BUSY && !f.latching && step < 3 && t - f.t_sub >= 300u * (step + 1)) {
            dcpf_reply(&f, 0, seq, t);
            if (++step == 3) {
                d.q[d.qt++ % 64] = f.seq_commit; /* the commit reaches the DCP's queue */
                if (d.qt - d.qh > d.max_depth)
                    d.max_depth = d.qt - d.qh;
            }
        }
        if (f.seq_done != done_seen) {
            done_seen = f.seq_done;
            if (done_seen > d.latched)
                (*ahead)++; /* the service said "displayed" for a swap the panel has not latched */
        }
    }
    *max_depth = d.max_depth;
    *shown_n = f.seq_done;
}

TEST(dflip_swaps_submitted_faster_than_vblank_leave_no_backlog)
{
    u32 depth, ahead, n;

    fast_guest(0, &depth, &ahead, &n); /* 073: finished at the reply */
    CHECK(depth > 8);                  /* the queue grows without bound: the 076 replay */
    CHECK(ahead > 100);
    fast_guest(8333, &depth, &ahead, &n); /* 077 */
    CHECK(depth <= 1);
    CHECK_EQ(ahead, 0);
    CHECK(n >= 105 && n <= 120); /* about 1 s of swaps: one period plus the reply time each (8.3 + 0.9 ms) */
}

/* ---- 079: the submit-anchored gate and the DCP's clock (DISPLAY.md 10.18) ---- */

/* A guest that flips only at its 120 Hz grid ticks (8333 us, each tick up to 700 us late, as the KMD's timer DPC on HW), when
 * the service is idle; the DCP answers each command after 300 us. Returns the swaps the panel got in 1 s and the ticks that had
 * to skip their flip. With 077's commit-anchored one-period gate a swap is "displayed" only 8333 us after its reply, which is
 * after the next tick: every other tick loses its flip (the 077 beat against the grid). The 079 gate counts from the submit and
 * ends margin us before the next tick, so every tick flips. */
static void grid_guest(u32 gate, bool sub, u32 *flips, u32 *skipped, u32 *dt_min, u32 *dt_max)
{
    u64 t, last_sub = 0;
    u32 seq = 0, step = 0, k = 0, rng = 12345;
    u64 next_tick = 1000;

    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    map(2, PA0 + 2 * FB_SIZE);
    CHECK_EQ(dcpf_set_gate(&f, gate), DCPF_OK);
    dcpf_set_gate_sub(&f, sub);
    *flips = *skipped = 0;
    *dt_min = ~0u;
    *dt_max = 0;
    for (t = 1000; t < 1001000; t += 10) {
        if (f.st == DCPF_ST_BUSY && !f.latching && step < 3 && t - f.t_sub >= 300u * (step + 1)) {
            dcpf_reply(&f, 0, seq, t);
            step++;
        }
        if (t >= next_tick) {
            (void)dcpf_latch_poll(&f, t); /* the tick's STATUS call polls first */
            if (f.st == DCPF_ST_IDLE) {
                struct dcpf_layer l;
                enum dcpf_act act;
                u8 slot;

                CHECK_EQ(dcpf_swap_decode(&f, (seq + 1) % 3, x3_of(W, H, DCPF_FMT_BGRA), STRIDE, 0, 0, &l, &slot), DCPF_OK);
                CHECK_EQ(dcpf_submit(&f, &l, slot, t, &seq, &act), DCPF_OK);
                if (last_sub) {
                    u32 dt = (u32)(t - last_sub);

                    if (dt < *dt_min)
                        *dt_min = dt;
                    if (dt > *dt_max)
                        *dt_max = dt;
                }
                last_sub = t;
                step = 0;
                (*flips)++;
            } else {
                (*skipped)++;
            }
            k++;
            rng = rng * 1103515245u + 12345u;
            next_tick = 1000 + (u64)k * 1000000 / 120 + (rng >> 16) % 700; /* the grid target plus the DPC's lateness */
        }
    }
}

TEST(grid_paced_swaps_with_a_submit_gate_flip_on_every_tick)
{
    u32 n, skipped, dmin, dmax;
    u64 out[6];

    grid_guest(8333, false, &n, &skipped, &dmin, &dmax); /* 077: from the commit */
    CHECK(skipped > 50);
    CHECK(n < 70);
    grid_guest(8333 - 1500, true, &n, &skipped, &dmin, &dmax); /* 079 */
    CHECK_EQ(skipped, 0);
    CHECK(n >= 119 && n <= 121);
    CHECK(dmin > 8333 - 700 && dmax < 8333 + 700); /* the submits keep the grid's cadence */
    dcpf_status(&f, 0, out);
    CHECK(out[2] & DCPF_ST_F_GATE_SUB);
    dcpf_probe(&f, true, out);
    CHECK(out[0] & DCPF_CAP_GATE_SUB);
    CHECK(out[0] & DCPF_CAP_TIMES);
}

TEST(submit_gate_never_ends_before_the_reply_and_keeps_its_end_when_late)
{
    setup();
    map(0, PA0);
    CHECK_EQ(dcpf_set_gate(&f, 6833), DCPF_OK);
    dcpf_set_gate_sub(&f, true);
    /* a reply later than the gate: the swap finishes at the next poll, not before its commit */
    (void)submit(0, 1000);
    CHECK_EQ(dcpf_reply(&f, 0, 1, 2000), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 5000), DCPF_ACT_END);
    CHECK(!dcpf_latch_poll(&f, 7900)); /* not committed yet */
    CHECK_EQ(dcpf_reply(&f, 0, 0, 9000), DCPF_ACT_NONE);
    CHECK(f.latching);
    CHECK_EQ(f.t_latch, 1000 + 6833);
    CHECK(dcpf_latch_poll(&f, 9000));
    CHECK_EQ(f.seq_done, 1);
    CHECK_EQ(f.late_max, 9000 - 7833);
}

TEST(clk_takes_the_stamp_cadence_and_the_offset_of_one_clock)
{
    struct dcpf_clk c = {0};
    const u64 hz = 24000000;
    u64 tag = 2767000000ull, rx;
    char line[512];

    CHECK_EQ(dcpf_ticks_us(24000, hz), 1000);
    CHECK_EQ(dcpf_ticks_us(24000000ull * 86400 * 365, hz), 31536000000000ull); /* a year, no overflow */
    for (u32 i = 0; i < 120; i++) {
        rx = tag + 24 * 300 + (i % 3) * 24 * 100; /* taken 300-500 us after the stamp */
        dcpf_clk_commit(&c, tag, rx, hz);
        tag += 200000; /* 8333.3 us */
    }
    CHECK_EQ(c.n, 120);
    CHECK_EQ(c.dt_n, 119);
    CHECK_EQ(c.dt_min, 8333);
    CHECK_EQ(c.dt_max, 8333);
    CHECK_EQ(c.hist[3], 119); /* 8000..8667 */
    CHECK_EQ(c.off_min, 300);
    CHECK_EQ(c.off_max, 500);
    dcpf_clk_commit(&c, c.last_tag, tag, hz); /* not above the last: bad, the intervals start again */
    CHECK_EQ(c.bad, 1);
    dcpf_clk_commit(&c, 0, tag, hz);
    CHECK_EQ(c.bad, 2);
    dcpf_clk_commit(&c, tag + 400000, tag + 400000 + 7200, hz);
    CHECK_EQ(c.dt_n, 119);
    CHECK(dcpf_clk_fmt(line, sizeof line, &c, hz) > 0);
    CHECK(strstr(line, "commits 121 bad 2") != NULL);
    CHECK(strstr(line, "<8.67 119") != NULL);
}

TEST(clk_drift_shows_a_second_clock)
{
    struct dcpf_clk c = {0};
    const u64 hz = 24000000;
    char line[512];

    /* the DCP's clock 100 ppm slow against ours: rx - tag grows by 2.4 ticks per 24000 */
    for (u64 i = 0; i < 1200; i++) {
        u64 rx = 1000000000ull + i * 200000, tag = rx - 7200 - i * 20;

        dcpf_clk_commit(&c, tag, rx, hz);
    }
    CHECK(dcpf_clk_fmt(line, sizeof line, &c, hz) > 0);
    CHECK(strstr(line, "drift 100000 ppb") != NULL);
}

/* 079: the op 0x13 polls of the DCP's queue. Measure: polls only inside the timer gate and never one that could outlive it; a swap still held at the
 * gate's end is counted. Gone gate: the swap finishes at "gone", the timer is the 50 ms fallback; no finish while a poll is at the DCP. */
TEST(wait_polls_measure_inside_the_gate_and_the_gone_gate_finishes_on_gone)
{
    char line[512];

    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    f.irq_on = true;
    CHECK_EQ(dcpf_set_gate(&f, 6833), DCPF_OK);
    dcpf_set_gate_sub(&f, true);
    dcpf_set_wait(&f, true, false);
    CHECK(!dcpf_wait_due(&f, 1000)); /* nothing latches */
    (void)submit(0, 1000);
    CHECK_EQ(dcpf_reply(&f, 0, 41, 1300), DCPF_ACT_LAYER);
    CHECK_EQ(f.swap_id, 41);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 1500), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 1700), DCPF_ACT_NONE);
    CHECK(f.latching); /* gate ends at 7833 */
    CHECK(dcpf_wait_due(&f, 1700));
    dcpf_wait_posted(&f, 1700);
    CHECK(!dcpf_wait_due(&f, 2000)); /* one at a time */
    CHECK(!dcpf_wait_reply(&f, DCPF_WAIT_HELD, 2200));
    CHECK(!dcpf_wait_due(&f, 2600)); /* every 1 ms */
    CHECK(dcpf_wait_due(&f, 2700));
    CHECK(!dcpf_wait_due(&f, 6400)); /* would outlive the gate (7833 - 1500) */
    dcpf_wait_posted(&f, 2700);
    CHECK(!dcpf_latch_poll(&f, 8000)); /* a poll is at the DCP: no finish */
    CHECK(!dcpf_wait_reply(&f, 0xe00002bcu, 8100)); /* held (the dispatcher's refusal) */
    CHECK(dcpf_latch_poll(&f, 8100));
    CHECK_EQ(f.n_held_end, 1);
    CHECK_EQ(f.seq_done, 1);
    /* the gone gate */
    dcpf_set_wait(&f, false, true);
    CHECK(f.wait_on);
    (void)submit(1, 9000);
    CHECK_EQ(dcpf_reply(&f, 0, 42, 9300), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 9500), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 9700), DCPF_ACT_NONE);
    CHECK_EQ(f.t_latch, 9700 + DCPF_GONE_MAX_US);
    CHECK(!dcpf_latch_poll(&f, 9700 + 6833)); /* the timer no longer ends it */
    CHECK(dcpf_wait_due(&f, 9700));
    dcpf_wait_posted(&f, 9700);
    CHECK(!dcpf_wait_reply(&f, DCPF_WAIT_HELD, 10000));
    dcpf_wait_posted(&f, 18000);
    CHECK(dcpf_wait_reply(&f, 0, 18400)); /* gone 8.7 ms after the commit: displayed now */
    CHECK_EQ(f.seq_done, 2);
    CHECK_EQ(f.st, DCPF_ST_IDLE);
    CHECK(dcpf_take_raise(&f));
    CHECK_EQ(f.n_gone, 1);
    CHECK_EQ(f.gone_hist[4], 1); /* 8.67 .. 9.33 ms */
    CHECK_EQ(f.id_gaps, 0);
    dcpf_note_id(&f, 50);
    CHECK_EQ(f.id_gaps, 1);
    /* an unknown answer stops the polls for that swap; a lost reply stops them for the boot */
    (void)submit(0, 20000);
    CHECK_EQ(dcpf_reply(&f, 0, 51, 20300), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 20500), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, 20700), DCPF_ACT_NONE);
    dcpf_wait_posted(&f, 20700);
    CHECK(!dcpf_wait_reply(&f, 0x80000102u, 21000));
    CHECK_EQ(f.n_wait_err, 1);
    CHECK(!dcpf_wait_due(&f, 30000));
    CHECK_EQ(f.t_latch, 20000 + 6833); /* back to the timer for this swap */
    CHECK(dcpf_latch_poll(&f, 26900));
    CHECK_EQ(f.n_gone_to, 0);
    dcpf_wait_lost(&f);
    CHECK(!f.wait_on && !f.gone_gate);
    CHECK(dcpf_wait_fmt(line, sizeof line, &f) > 0);
    CHECK(strstr(line, "dcp queue (079) off, polls 5, gone 1 mean 8700 max 8700 us") != NULL);
}

/* 080: one pipelined-style swap through the gone gate, gone at t_gone */
static void swap_gone_at(u32 slot, u64 t_sub, u64 t_gone)
{
    (void)submit(slot, t_sub);
    CHECK_EQ(dcpf_reply(&f, 0, 0, t_sub + 100), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_reply(&f, 0, 0, t_sub + 200), DCPF_ACT_END);
    CHECK_EQ(dcpf_reply(&f, 0, 0, t_sub + 300), DCPF_ACT_NONE);
    dcpf_wait_posted(&f, t_gone - 100);
    CHECK(dcpf_wait_reply(&f, 0, t_gone));
}

TEST(gone_to_gone_histogram_and_the_ts_line)
{
    char line[512];

    setup();
    map(0, PA0);
    map(1, PA0 + FB_SIZE);
    CHECK_EQ(dcpf_set_gate(&f, 6833), DCPF_OK);
    dcpf_set_wait(&f, false, true);
    f.ts_on = true;
    f.ts_val = DCPF_TS1_VALUE;
    swap_gone_at(0, 1000, 5000);           /* the first gone: no interval */
    swap_gone_at(1, 6000, 5000 + 8333);    /* 120 Hz frame */
    swap_gone_at(0, 14000, 13333 + 16667); /* 60 Hz frame */
    swap_gone_at(1, 31000, 30000 + 8400);
    swap_gone_at(0, 300000, 305000);       /* after an idle gap */
    CHECK_EQ(f.gg_n, 3);
    CHECK_EQ(f.gg_hist[2], 2); /* 7.3 .. 9.3 ms */
    CHECK_EQ(f.gg_hist[5], 1); /* 15.7 .. 17.7 ms */
    CHECK_EQ(f.gg_idle, 1);
    CHECK_EQ(f.gg_min, 8333);
    CHECK_EQ(f.gg_max, 16667);
    f.n_ts_sent = 5;
    dcpf_ts_reply(&f, 0);
    dcpf_ts_reply(&f, 0x8000000au);
    CHECK_EQ(f.n_ts_ok, 1);
    CHECK_EQ(f.n_ts_err, 1);
    CHECK(dcpf_ts_fmt(line, sizeof line, &f) > 0);
    CHECK(strstr(line, "swap ts (080) on ts1 120, sent 5 ok 1 refused 1 (last 0x8000000a)") != NULL);
    CHECK(strstr(line, "n 3 mean 11133 min 8333 max 16667 us, h <4.2ms 0 <7.3 0 <9.3 2 <12.5 0 <15.7 0 <17.7 1 <34 0 more 0, idle 1") != NULL);
    dcpf_gg_reset(&f);
    CHECK_EQ(f.gg_n, 0);
    CHECK_EQ(f.gg_hist[2], 0);
    swap_gone_at(1, 306000, 305000 + 8333); /* the window starts again; the last gone still counts as the previous one */
    CHECK_EQ(f.gg_n, 1);
    CHECK_EQ(f.gg_hist[2], 1);
}

/* the range flush of the display DART in dcp_zc.c (its map / unmap flush): the register sequence of the display DART's map / unmap flush, shared with dcpx (dart_range.h) */
struct rf_log {
    u32 n, off[8], val[8];
    u32 barriers_before[8]; /* barriers seen when the write happened */
    u32 barriers;
};

static void rf_wr(void *ctx, u32 off, u32 v)
{
    struct rf_log *l = ctx;

    l->off[l->n] = off;
    l->val[l->n] = v;
    l->barriers_before[l->n++] = l->barriers;
}

static void rf_barrier(void *ctx)
{
    ((struct rf_log *)ctx)->barriers++;
}

TEST(range_flush_of_a_slot_writes_start_end_then_cmd_and_unmap_uses_the_same_words)
{
    struct rf_log l;
    u64 iova = dcpf_slot_iova(0);
    const struct dart_range_io io = {rf_wr, rf_barrier, &l};

    /* map: a slot of 3600 16 KiB pages at the slot's IOVA */
    memset(&l, 0, sizeof l);
    CHECK_EQ(dart_range_post(&io, 0, iova, 3600), 0);
    CHECK_EQ(l.n, 3);
    CHECK_EQ(l.off[0], 0x98);
    CHECK_EQ(l.val[0], (u32)((iova >> 14) << 2));
    CHECK_EQ(l.off[1], 0xa0);
    CHECK_EQ(l.val[1], (u32)(((iova + 3599ull * 0x4000) >> 14) << 2)); /* the last page inclusive */
    CHECK_EQ(l.off[2], 0x80);
    CHECK_EQ(l.val[2], 0xe100);
    CHECK_EQ(l.barriers_before[0], 1); /* a barrier before START, one before CMD */
    CHECK_EQ(l.barriers_before[2], 2);
    CHECK_EQ(l.val[1] - l.val[0], 3599u * 4);
    /* unmap of the same slot: the same words */
    {
        struct rf_log u;
        const struct dart_range_io iou = {rf_wr, rf_barrier, &u};

        memset(&u, 0, sizeof u);
        CHECK_EQ(dart_range_post(&iou, 0, iova, 3600), 0);
        CHECK_EQ(u.n, 3);
        CHECK(memcmp(u.off, l.off, sizeof u.off) == 0);
        CHECK(memcmp(u.val, l.val, sizeof u.val) == 0);
    }
    /* a refused range writes nothing and barriers nothing */
    memset(&l, 0, sizeof l);
    CHECK_EQ(dart_range_post(&io, 0, iova, 0), -1);
    CHECK_EQ(dart_range_post(&io, 0, iova + 0x1000, 1), -1);
    CHECK_EQ(l.n, 0);
    CHECK_EQ(l.barriers, 0);
}

/* ---- op 18: the internal panel's brightness ---- */

static struct dcpf_bl b;

static int bl(u64 x2, u64 out[6])
{
    return dcpf_bl_call(&b, x2, 0, out);
}

TEST(brightness_outside_2_to_400_nits_is_refused_and_changes_nothing)
{
    static const u64 bad[] = {0, 1, 199, 40001, 40000ull * 65536, 0x100000000ull + 5000, 0xffffffffull, ~1ull, 1ull << 63};
    const struct dcpf_bl zero = {0};
    u64 out[6];

    setup();
    b = zero;
    for (u32 i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        CHECK_EQ(bl(bad[i], out), DCPF_E_INVALID);
        CHECK(memcmp(&b, &zero, sizeof b) == 0);
        CHECK_EQ(dcpf_bl_due(&b, &f, 1000000), DCPF_BL_NONE);
    }
    CHECK_EQ(dcpf_bl_call(&b, 5000, 1, out), DCPF_E_INVALID); /* x3 is reserved */
    CHECK(memcmp(&b, &zero, sizeof b) == 0);
    CHECK_EQ(bl(200, out), DCPF_OK);
    CHECK_EQ(b.want, 200);
    CHECK_EQ(bl(40000, out), DCPF_OK);
    CHECK_EQ(b.want, 40000);
    CHECK_EQ(out[4], 200 | (40000ull << 32));
    CHECK_EQ(bl(0, out), DCPF_E_INVALID); /* a refusal keeps the value that waits */
    CHECK_EQ(b.want, 40000);
}

TEST(brightness_body_is_the_firmwares_and_holds_the_bounds_itself)
{
    u32 body[2] = {7, 7};
    u64 out[6];

    b = (struct dcpf_bl){0};
    CHECK_EQ(dcpf_bl_body(&b, body), -1); /* nothing wanted */
    b.want = 199;
    CHECK_EQ(dcpf_bl_body(&b, body), -1);
    b.want = 40001;
    CHECK_EQ(dcpf_bl_body(&b, body), -1);
    b.want = ~0u;
    CHECK_EQ(dcpf_bl_body(&b, body), -1);
    CHECK_EQ(body[0], 7);
    CHECK_EQ(body[1], 7);
    b.want = 0;
    CHECK_EQ(bl(8000, out), DCPF_OK);
    CHECK_EQ(dcpf_bl_body(&b, body), 0);
    CHECK_EQ(body[0], 1);
    CHECK_EQ(body[1], 0x500000); /* 80 nits: the value iBoot sends */
    b.want = 40000;
    CHECK_EQ(dcpf_bl_body(&b, body), 0);
    CHECK_EQ(body[1], 400u << 16);
    b.want = 200;
    CHECK_EQ(dcpf_bl_body(&b, body), 0);
    CHECK_EQ(body[1], 2u << 16);
}

TEST(brightness_sends_nothing_without_a_call)
{
    setup();
    b = (struct dcpf_bl){0};
    for (u64 t = 0; t < 10000000; t += 1000)
        CHECK_EQ(dcpf_bl_due(&b, &f, t), DCPF_BL_NONE);
    CHECK(!dcpf_bl_timeout(&b, 10000000));
}

TEST(brightness_is_one_command_per_tick_period_and_the_newest_value_wins)
{
    u64 out[6], t0 = 5000000, last = 0;
    u32 n = 0, v = 1000;

    setup();
    b = (struct dcpf_bl){0};
    /* a second of a slider: a new value every ms, 17 vCPUs tick every 0.6 ms, the DCP answers at once */
    for (u64 t = t0; t < t0 + 1000000; t += 600) {
        CHECK_EQ(bl(++v, out), DCPF_OK);
        if (dcpf_bl_due(&b, &f, t) != DCPF_BL_NONE) {
            CHECK_EQ(dcpf_bl_due(&b, &f, t), DCPF_BL_SET); /* a value that waits goes before a read back */
            CHECK(!n || t - last >= DCPF_BL_GAP_US);
            last = t;
            n++;
            dcpf_bl_posted(&b, DCPF_BL_SET, t);
            CHECK_EQ(b.sent, v);
            CHECK_EQ(dcpf_bl_due(&b, &f, t), DCPF_BL_NONE); /* its reply is out */
            dcpf_bl_reply(&b, 0, 0, false);
            CHECK_EQ(b.done, v);
        }
    }
    CHECK(n > 90 && n <= 100);
    /* no second command while the first has no reply, however long */
    CHECK_EQ(bl(9000, out), DCPF_OK);
    dcpf_bl_posted(&b, DCPF_BL_SET, last + DCPF_BL_GAP_US);
    CHECK_EQ(bl(9100, out), DCPF_OK);
    CHECK_EQ(dcpf_bl_due(&b, &f, last + 10 * DCPF_BL_GAP_US), DCPF_BL_NONE);
}

TEST(brightness_waits_for_a_swap_that_is_being_handed_over)
{
    u64 out[6], t = 1000000;

    setup();
    CHECK_EQ(dcpf_set_gate(&f, 8333), DCPF_OK);
    map(0, PA0);
    b = (struct dcpf_bl){0};
    CHECK_EQ(bl(20000, out), DCPF_OK);
    submit(0, t);
    CHECK_EQ(dcpf_bl_due(&b, &f, t), DCPF_BL_NONE); /* begin is out */
    CHECK_EQ(dcpf_reply(&f, 0, 5, t + 100), DCPF_ACT_LAYER);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 100), DCPF_BL_NONE);
    CHECK_EQ(dcpf_reply(&f, 0, 0, t + 200), DCPF_ACT_END);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 200), DCPF_BL_NONE);
    CHECK_EQ(dcpf_reply(&f, 0, 0, t + 300), DCPF_ACT_NONE);
    CHECK(f.latching);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 300), DCPF_BL_SET); /* the DCP has the whole swap */
    dcpf_bl_posted(&b, DCPF_BL_SET, t + 300);
    /* the swap ends at its gate and the next one starts while the brightness has no reply */
    CHECK(dcpf_latch_poll(&f, t + 300 + 8333));
    submit(0, t + 9000);
    CHECK_EQ(f.st, DCPF_ST_BUSY);
    /* a dead flip service sends no brightness either */
    dcpf_bl_reply(&b, 0, 0, false);
    CHECK_EQ(bl(21000, out), DCPF_OK);
    dcpf_fault(&f, false);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 1000000), DCPF_BL_NONE);
}

TEST(brightness_answers_what_the_firmware_said)
{
    u64 out[6], t = 1000000;

    setup();
    b = (struct dcpf_bl){0};
    /* the first question reads the DCP's own value, which iBoot set */
    CHECK_EQ(bl(DCPF_BL_QUERY, out), DCPF_OK);
    CHECK_EQ(out[0], 0);
    CHECK_EQ(out[2], 0);
    CHECK_EQ(dcpf_bl_due(&b, &f, t), DCPF_BL_GET);
    dcpf_bl_posted(&b, DCPF_BL_GET, t);
    dcpf_bl_reply(&b, 0, 80u << 16, true);
    CHECK_EQ(bl(DCPF_BL_QUERY, out), DCPF_OK);
    CHECK_EQ(out[1], 8000);
    CHECK_EQ(out[2], (u64)DCPF_BL_F_READ << 32);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 1000000), DCPF_BL_NONE); /* asked once, not at every question */
    /* a set: pending, accepted, then read back once */
    t += 1000000;
    CHECK_EQ(bl(20000, out), DCPF_OK);
    CHECK_EQ(out[2], 20000 | ((u64)(DCPF_BL_F_PENDING | DCPF_BL_F_READ) << 32));
    dcpf_bl_posted(&b, DCPF_BL_SET, t);
    CHECK_EQ(bl(DCPF_BL_QUERY, out), DCPF_OK);
    CHECK_EQ(out[2] >> 32, DCPF_BL_F_PENDING | DCPF_BL_F_READ);
    dcpf_bl_reply(&b, 0, 0, false);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + DCPF_BL_SETTLE_US - 1), DCPF_BL_NONE); /* a slider that still moves is not asked */
    CHECK_EQ(dcpf_bl_due(&b, &f, t + DCPF_BL_SETTLE_US), DCPF_BL_GET);
    dcpf_bl_posted(&b, DCPF_BL_GET, t + DCPF_BL_SETTLE_US);
    dcpf_bl_reply(&b, 0, 200u << 16, true);
    CHECK_EQ(bl(20000, out), DCPF_OK); /* the same value again needs no command */
    CHECK_EQ(out[0], 20000);
    CHECK_EQ(out[1], 20000);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 1000000), DCPF_BL_NONE);
    /* a refusal: the last accepted value stays, nothing is repeated, the code is there; the next value goes */
    t += 1000000;
    CHECK_EQ(bl(30000, out), DCPF_OK);
    dcpf_bl_posted(&b, DCPF_BL_SET, t);
    dcpf_bl_reply(&b, 0x8000000au, 0, false);
    CHECK_EQ(bl(DCPF_BL_QUERY, out), DCPF_OK);
    CHECK_EQ(out[0], 20000);
    CHECK_EQ(out[2] >> 32, DCPF_BL_F_READ | DCPF_BL_F_REFUSED);
    CHECK_EQ(out[3] & 0xffffffffu, 0x8000000au);
    CHECK_EQ(out[5], 1);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 50000), DCPF_BL_NONE);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + DCPF_BL_SETTLE_US), DCPF_BL_GET);
}

TEST(brightness_after_a_dropped_ring_is_sent_again_and_a_lost_reply_ends_it)
{
    u64 out[6], t = 1000000;

    setup();
    b = (struct dcpf_bl){0};
    CHECK_EQ(bl(20000, out), DCPF_OK);
    dcpf_bl_posted(&b, DCPF_BL_SET, t);
    dcpf_bl_forget(&b);
    CHECK_EQ(b.want, 20000);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + DCPF_BL_GAP_US), DCPF_BL_SET);
    dcpf_bl_posted(&b, DCPF_BL_SET, t + DCPF_BL_GAP_US);
    CHECK_EQ(bl(21000, out), DCPF_OK);
    dcpf_bl_forget(&b);
    CHECK_EQ(b.want, 21000); /* a newer value is not overwritten */
    dcpf_bl_posted(&b, DCPF_BL_SET, t);
    CHECK(!dcpf_bl_timeout(&b, t + DCPF_BL_TIMEOUT_US - 1));
    CHECK(dcpf_bl_timeout(&b, t + DCPF_BL_TIMEOUT_US));
    CHECK(!dcpf_bl_timeout(&b, t + 2 * DCPF_BL_TIMEOUT_US));
    CHECK_EQ(bl(22000, out), DCPF_E_NO_SESSION);
    CHECK_EQ(out[2] >> 32, DCPF_BL_F_OFF);
    CHECK_EQ(dcpf_bl_due(&b, &f, t + 10000000), DCPF_BL_NONE);
    CHECK_EQ(f.st, DCPF_ST_IDLE); /* the flips go on */
}

TEST(brightness_capability_is_a_bit_of_its_own_and_off_by_default)
{
    u64 out[6];

    setup();
    dcpf_probe(&f, true, out);
    CHECK_EQ(out[0] & DCPF_CAP_BRIGHTNESS, 0);
    f.bl = true;
    dcpf_probe(&f, true, out);
    CHECK_EQ(out[0] & DCPF_CAP_BRIGHTNESS, 1u << 12);
    dcpf_probe(&f, false, out);
    CHECK_EQ(out[0], 0);
}
