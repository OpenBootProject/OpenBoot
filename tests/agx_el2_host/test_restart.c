// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host tests of the stop plan (openboot/src/agx_restart.c), pure: the ordered steps of `agxfw stop` for the two orders of the task notes section E,
 * the refusal before anything is touched, and an exhaustive sweep of the inputs against an independent oracle. */
#include <string.h>
#include "agx_test.h"
#include "agx_restart.h"

static struct agx_rs_in base(void)
{
    struct agx_rs_in in = {0};

    in.role1 = in.asc0 = in.fw_live = true;
    return in;
}

static struct agx_rs_in all_on(void)
{
    struct agx_rs_in in = base();

    in.cand_asc_halt = in.cand_rtkit_pwr = in.cand_devctl = in.cand_power = in.cand_parked = in.cand_ctx0_clear = in.cand_snapshot = true;
    return in;
}

TEST(the_default_build_refuses_at_the_first_halt_and_names_the_row_and_the_question) {
    struct agx_rs_plan p;
    struct agx_rs_in in = base();

    agx_rs_plan_build(&p, &in);
    CHECK(p.refused);
    CHECK_EQ(p.refuse_step, AGX_RS_HALT1);
    CHECK_STR(p.step[AGX_RS_HALT1].row, "A24");
    CHECK_STR(p.step[AGX_RS_HALT1].q, "Q1/Q12");
    CHECK_EQ(p.refused_mask, (1u << AGX_RS_HALT1) | (1u << AGX_RS_HALT0));
    CHECK(strstr(p.step[AGX_RS_HALT1].why, "AGX_STOP_ASC_HALT=1") != NULL);
    CHECK_EQ(p.n, (unsigned)AGX_RS_COUNT - 1u); /* the hidden gfx-reset-pulse is not counted */
    CHECK(p.step[AGX_RS_GFXRESET].hidden && p.num[AGX_RS_GFXRESET] == 0 && p.num[AGX_RS_RESET] == (unsigned)AGX_RS_COUNT - 1u);
}

TEST(without_role_1_only_the_role_0_halt_is_missing) {
    struct agx_rs_plan p;
    struct agx_rs_in in = base();

    in.role1 = false;
    agx_rs_plan_build(&p, &in);
    CHECK_EQ(p.refuse_step, AGX_RS_HALT0);
    CHECK_STR(p.step[AGX_RS_HALT0].row, "A21");
    CHECK(p.step[AGX_RS_HALT1].skip && !p.step[AGX_RS_HALT1].enabled);
    CHECK(p.step[AGX_RS_RTKIT1].skip);
}

TEST(a_boot_that_never_reached_run_needs_no_halt_and_no_flag) {
    struct agx_rs_plan p;
    struct agx_rs_in in = base();

    in.role1 = in.asc0 = in.fw_live = false;
    agx_rs_plan_build(&p, &in);
    CHECK(!p.refused);
    CHECK(p.step[AGX_RS_HALT0].skip && p.step[AGX_RS_HALT1].skip && p.step[AGX_RS_LIVE_CLEAR].skip);
    CHECK(p.step[AGX_RS_BRINGUP].enabled && p.step[AGX_RS_RESET].enabled);
}

TEST(all_candidates_on_the_orderly_soft_plan_runs_every_step_but_devctl_power_and_the_missing_snapshot) {
    struct agx_rs_plan p;
    struct agx_rs_in in = all_on();

    agx_rs_plan_build(&p, &in);
    CHECK(!p.refused);
    CHECK_EQ(p.refuse_step, -1);
    CHECK(p.step[AGX_RS_DEVCTL].skip);
    CHECK(strstr(p.step[AGX_RS_DEVCTL].why, "no sender exists") != NULL);
    CHECK(p.step[AGX_RS_POWER].skip);
    CHECK(strstr(p.step[AGX_RS_POWER].why, "soft") != NULL);
    CHECK(p.step[AGX_RS_SNAPSHOT].skip); /* snap_taken false */
    CHECK(p.step[AGX_RS_RTKIT1].enabled && p.step[AGX_RS_RTKIT0].enabled);
    CHECK_EQ(p.n_enabled, AGX_RS_COUNT - 4u);
    CHECK_STR(p.step[AGX_RS_CTX0].name, "ctx0-record-clear");
    CHECK_EQ(p.step[AGX_RS_CTX0].status, AGX_RS_CANDIDATE);
    in.cand_ctx0_clear = false;
    in.snap_taken = true;
    agx_rs_plan_build(&p, &in);
    CHECK_STR(p.step[AGX_RS_CTX0].name, "ctx0-record-keep");
    CHECK_EQ(p.step[AGX_RS_CTX0].status, AGX_RS_OURS);
    CHECK(p.step[AGX_RS_SNAPSHOT].enabled);
}

TEST(the_halts_come_in_the_inventory_order_role_1_first_then_role_0_then_fw_live_then_the_teardown) {
    struct agx_rs_plan p;
    struct agx_rs_in in = all_on();

    agx_rs_plan_build(&p, &in);
    CHECK(AGX_RS_DISARM < AGX_RS_RTKIT1 && AGX_RS_RTKIT1 < AGX_RS_RTKIT0 && AGX_RS_RTKIT0 < AGX_RS_HALT1);
    CHECK(AGX_RS_HALT1 < AGX_RS_HALT0 && AGX_RS_HALT0 < AGX_RS_LIVE_CLEAR && AGX_RS_LIVE_CLEAR < AGX_RS_UCTX);
    CHECK(AGX_RS_UCTX < AGX_RS_RENDER && AGX_RS_RENDER < AGX_RS_RTBUF && AGX_RS_RTBUF < AGX_RS_BRINGUP); /* C7: buffers before the shared-L2 unlink */
    CHECK(AGX_RS_BRINGUP < AGX_RS_POWER && AGX_RS_POWER < AGX_RS_POOL && AGX_RS_POOL < AGX_RS_GFXRESET && AGX_RS_GFXRESET < AGX_RS_RESET);   /* C16: power is the last hardware step */
    for (unsigned i = 0; i < AGX_RS_COUNT; i++)
        CHECK_EQ(p.step[i].id, i);
}

TEST(full_mode_needs_the_power_candidate_and_soft_never_does) {
    struct agx_rs_plan p;
    struct agx_rs_in in = all_on();

    in.full = true;
    in.cand_power = false;
    agx_rs_plan_build(&p, &in);
    CHECK(p.refused);
    CHECK_EQ(p.refuse_step, AGX_RS_POWER);
    CHECK_STR(p.step[AGX_RS_POWER].row, "A7");
    CHECK_STR(p.step[AGX_RS_POWER].q, "Q5/Q13/Q14");
    in.cand_power = true;
    agx_rs_plan_build(&p, &in);
    CHECK(!p.refused && p.step[AGX_RS_POWER].enabled && p.step[AGX_RS_POWER].mandatory);
    in.full = false;
    in.cand_power = false;
    agx_rs_plan_build(&p, &in);
    CHECK(!p.refused && p.step[AGX_RS_POWER].skip);
}

TEST(the_forced_order_skips_the_message_steps_and_the_job_wait) {
    struct agx_rs_plan p;
    struct agx_rs_in in = all_on();

    in.forced = true;
    in.jobs = true;
    in.e730 = 1;
    in.sapt_fatal = true;
    in.crash = true;
    agx_rs_plan_build(&p, &in);
    CHECK(!p.refused);
    CHECK(p.step[AGX_RS_DEVCTL].skip && p.step[AGX_RS_RTKIT1].skip && p.step[AGX_RS_RTKIT0].skip);
    CHECK(strstr(p.step[AGX_RS_RTKIT0].why, "forced") != NULL);
    CHECK(p.step[AGX_RS_HALT1].enabled && p.step[AGX_RS_HALT0].enabled && p.step[AGX_RS_DISARM].enabled);
    in.forced = false;
    agx_rs_plan_build(&p, &in);
    CHECK(p.refused);
}

TEST(each_orderly_precondition_refuses_the_first_step_with_its_own_row) {
    struct agx_rs_plan p;
    struct agx_rs_in in;

    in = all_on(); in.jobs = true;
    agx_rs_plan_build(&p, &in);
    CHECK_EQ(p.refuse_step, AGX_RS_JOBS); CHECK_STR(p.step[AGX_RS_JOBS].row, "E1");
    in = all_on(); in.e730 = 1;
    agx_rs_plan_build(&p, &in);
    CHECK_EQ(p.refuse_step, AGX_RS_JOBS); CHECK_STR(p.step[AGX_RS_JOBS].row, "B7");
    CHECK(strstr(p.step[AGX_RS_JOBS].why, "forced") != NULL);
    in = all_on(); in.sapt_fatal = true;
    agx_rs_plan_build(&p, &in);
    CHECK_STR(p.step[AGX_RS_JOBS].row, "C15"); CHECK_STR(p.step[AGX_RS_JOBS].q, "Q8");
    in = all_on(); in.crash = true;
    agx_rs_plan_build(&p, &in);
    CHECK_STR(p.step[AGX_RS_JOBS].row, "D6");
    in = all_on(); in.fault_latched = true; in.forced = true;
    agx_rs_plan_build(&p, &in);
    CHECK(p.refused); /* the latch refuses even the forced order */
    CHECK_STR(p.step[AGX_RS_JOBS].row, "C16");
}

TEST(a_parked_gpu_refuses_without_the_candidate_and_passes_with_it) {
    struct agx_rs_plan p;
    struct agx_rs_in in = all_on();

    in.parked = true;
    in.cand_parked = false;
    agx_rs_plan_build(&p, &in);
    CHECK(p.refused);
    CHECK_EQ(p.refuse_step, AGX_RS_PARKED);
    CHECK_STR(p.step[AGX_RS_PARKED].row, "B6");
    CHECK_STR(p.step[AGX_RS_PARKED].q, "Q15");
    CHECK(strstr(p.step[AGX_RS_PARKED].why, "0x200000") != NULL);
    in.cand_parked = true;
    agx_rs_plan_build(&p, &in);
    CHECK(!p.refused);
    in.forced = true;
    in.cand_parked = false;
    agx_rs_plan_build(&p, &in);
    CHECK(p.refused); /* the forced order reads the same windows */
}

TEST(the_gfx_reset_pulse_is_hidden_by_default_and_a_visible_mandatory_soft_step_with_the_flag) {
    struct agx_rs_plan p;
    struct agx_rs_in in = all_on();

    agx_rs_plan_build(&p, &in);
    CHECK(p.step[AGX_RS_GFXRESET].hidden && !p.refused);
    in.cand_gfx_reset = true;
    in.gfx_on = true;
    agx_rs_plan_build(&p, &in);
    CHECK(!p.step[AGX_RS_GFXRESET].hidden && p.step[AGX_RS_GFXRESET].enabled && p.step[AGX_RS_GFXRESET].mandatory);
    CHECK_EQ(p.n, (unsigned)AGX_RS_COUNT);
    CHECK_EQ(p.num[AGX_RS_GFXRESET], (unsigned)AGX_RS_RESET); /* 18, struct-reset 19 */
    in.gfx_on = false; /* powered off or parked: refused before anything is touched */
    agx_rs_plan_build(&p, &in);
    CHECK(p.refused && p.refuse_step == AGX_RS_GFXRESET);
    CHECK_STR(p.step[AGX_RS_GFXRESET].row, "A7");
    CHECK_STR(p.step[AGX_RS_GFXRESET].q, "Q27");
    in.full = true; /* a full stop has no active domain to pulse: skipped, not refused */
    agx_rs_plan_build(&p, &in);
    CHECK(!p.refused && p.step[AGX_RS_GFXRESET].skip && !p.step[AGX_RS_GFXRESET].hidden);
}

/* every combination of the inputs against an oracle written from the inventory rules, independently of the module */
TEST(exhaustive_sweep_of_the_inputs_matches_the_inventory_rules) {
    unsigned combos = 0;

    for (unsigned m = 0; m < (1u << 15); m++) {
        struct agx_rs_in in = {0};
        struct agx_rs_plan p;
        bool want, msgs_skipped;
        int first = -1;

        in.forced = m & 1; in.full = m >> 1 & 1; in.parked = m >> 2 & 1; in.e730 = m >> 3 & 1; in.role1 = m >> 4 & 1;
        in.asc0 = m >> 5 & 1; in.fw_live = m >> 6 & 1; in.jobs = m >> 7 & 1; in.sapt_fatal = m >> 8 & 1; in.crash = m >> 9 & 1;
        in.cand_asc_halt = m >> 10 & 1; in.cand_rtkit_pwr = m >> 11 & 1; in.cand_power = m >> 12 & 1; in.cand_parked = m >> 13 & 1;
        in.fault_latched = m >> 14 & 1;
        in.role1 = in.role1 && in.asc0; /* role 1 is only booted behind role 0 */
        agx_rs_plan_build(&p, &in);
        want = in.fault_latched || (!in.forced && (in.e730 || in.sapt_fatal || in.crash || in.jobs)) || (in.parked && !in.cand_parked) ||
               (!in.cand_asc_halt && (in.role1 || in.asc0)) || (in.full && !in.cand_power);
        CHECK_EQ(p.refused, want);
        for (unsigned i = 0; i < AGX_RS_COUNT; i++)
            if (p.refused_mask >> i & 1) {
                first = (int)i;
                break;
            }
        CHECK_EQ(p.refuse_step, p.refused ? first : -1);
        msgs_skipped = in.forced || !in.cand_rtkit_pwr;
        CHECK_EQ(p.step[AGX_RS_RTKIT0].enabled, !msgs_skipped && in.asc0);
        CHECK_EQ(p.step[AGX_RS_RTKIT1].enabled, !msgs_skipped && in.role1);
        CHECK(p.step[AGX_RS_DEVCTL].skip && !p.step[AGX_RS_DEVCTL].enabled);
        CHECK_EQ(p.step[AGX_RS_POWER].skip, !in.full);
        CHECK_EQ(p.step[AGX_RS_HALT1].skip, !in.role1);
        CHECK_EQ(p.step[AGX_RS_HALT0].skip, !in.asc0);
        CHECK_EQ(p.step[AGX_RS_LIVE_CLEAR].skip, !in.fw_live);
        /* a refused plan never has an enabled step that the refusal depends on, and every refusal names a row and a question */
        if (p.refused) {
            CHECK(p.step[p.refuse_step].row[0] != 0 && p.step[p.refuse_step].q[0] != 0 && p.step[p.refuse_step].why[0] != 0);
            CHECK(!p.step[p.refuse_step].enabled);
        }
        combos++;
    }
    CHECK_EQ(combos, 1u << 15);
}
