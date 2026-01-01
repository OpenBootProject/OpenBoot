// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* sideload_gate.h: when the main core lets the debug core show the TADFU interface (the mailbox's sl_ready). */
#include "dbg_test.h"
#include "sideload_gate.h"

static struct sl_gate g;
static struct sl_gate_in all_settled = {.usb_settled = true, .mtp_settled = true, .policy_decided = true, .ui_idle = true};

static void fresh(void)
{
    g = (struct sl_gate){0};
}

TEST(gate_is_shut_until_every_boot_time_bring_up_has_settled) {
    struct sl_gate_in in = all_settled;

    fresh();
    in.usb_settled = false; /* drd2's auto bring-up still runs, or a plugged stick is not through enumerate/discover */
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    in = all_settled;
    in.mtp_settled = false; /* the MTP coprocessor, the trackpad firmware, the keyboard backlight */
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    in = all_settled;
    in.policy_decided = false; /* the boot policy's one evaluation has not happened */
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    in = all_settled;
    in.ui_idle = false; /* the first full paint of the menu is still being flushed */
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    CHECK(!g.open && !g.booted);
}

TEST(gate_opens_on_the_step_the_last_input_settles_and_says_so_once) {
    struct sl_gate_in in = all_settled;

    fresh();
    in.ui_idle = false;
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    in.ui_idle = true;
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED); /* the step that prints the console line */
    CHECK(g.open);
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPEN);
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPEN);
}

TEST(gate_stays_open_when_the_ui_or_the_other_boot_inputs_move_again_after_the_boot) {
    struct sl_gate_in in = all_settled;

    fresh();
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED);
    in.ui_idle = false; /* a key press, the trackpad pointer, the uptime clock: ordinary UI work is not a bring-up */
    in.mtp_settled = false;
    in.policy_decided = false; /* `boot auto` re-arms the policy: the launch follows, the interface is not pulled for it */
    in.usb_settled = false;    /* a hot-plugged stick's enumerate: only a running bring-up closes the gate */
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPEN);
    CHECK(g.open);
}

TEST(gate_shuts_while_a_bring_up_runs_and_opens_again_after_it) {
    struct sl_gate_in in = all_settled;

    fresh();
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED);
    in.bringup_running = true; /* usb2 start, a re-plug init of drd2 */
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    CHECK(!g.open);
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    in.bringup_running = false;
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED); /* said again: the interface is back */
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPEN);
}

TEST(a_bring_up_before_the_boot_has_settled_does_not_latch_the_boot) {
    struct sl_gate_in in = all_settled;

    fresh();
    in.bringup_running = true;
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_SHUT);
    CHECK(!g.booted); /* the boot-time inputs were fine, but the bring-up that runs is not over: nothing is latched */
    in.bringup_running = false;
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED);
}

TEST(a_command_that_closes_the_gate_makes_the_next_step_say_opened) {
    struct sl_gate_in in = all_settled;

    fresh();
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED);
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPEN);
    sl_gate_close(&g); /* the monitor's usb2 start is about to run on the main core: the mailbox flag goes to 0 first */
    CHECK(!g.open);
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED);
}

TEST(closing_a_gate_that_never_opened_changes_nothing) {
    struct sl_gate_in in = all_settled;

    fresh();
    sl_gate_close(&g);
    CHECK(!g.open && !g.booted);
    CHECK_EQ(sl_gate_step(&g, &in), SL_GATE_OPENED);
}
