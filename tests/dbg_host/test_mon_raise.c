// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor binding of `cpuperf raise`, `cpuperf bias`, `cpuperf start` and `cpuperf gts` (dbg_mon.c under CPUPERF_GUARD, CPUPERF_RAISE and
 * SMC_PROBE_UI): the words post to the main core's mailbox with their arguments; the debug core's own `cpuperf` (status) is untouched. The group
 * includes test_mon.c for its fixture. */
#include "test_mon.c"
#include "cpuperf_greq.h"

TEST(mon_raise_posts_cluster_and_idx)
{
    start();
    qrcmd_send("cpuperf raise 1 4");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_RAISE);
    CHECK_EQ(mbox.req_arg[0], 1);
    CHECK_EQ(mbox.req_arg[1], 4);
    answer_mbox(0, "cpuperf: raise c1 psc 0x2 -> 0x2000006 (idx 0 -> 4, 2652 MHz)");
    CHECK(strstr(collect(drain()), "raise c1 psc"));
    CHECK(last_is("OK"));
}

TEST(mon_raise_needs_exactly_two_numbers)
{
    start();
    CHECK(strstr(qrcmd_out("cpuperf raise"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf raise 1"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf raise 1 2 3"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf raise 1 x"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf raise -1 2"), "bad arguments")); /* no sign on a cluster or an index */
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_bias_takes_a_signed_number)
{
    start();
    qrcmd_send("cpuperf bias 35000");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_BIAS);
    CHECK_EQ((s64)mbox.req_arg[0], 35000);
    answer_mbox(0, "cpuperf: bias 0 -> 35000 mC");
    CHECK(strstr(collect(drain()), "bias 0 -> 35000"));
    qrcmd_send("cpuperf bias -35000");
    CHECK_EQ((s64)mbox.req_arg[0], -35000);
    answer_mbox(0, "cpuperf: bias 35000 -> -35000 mC");
    drain();
    qrcmd_send("cpuperf bias 0");
    CHECK_EQ((s64)mbox.req_arg[0], 0);
    answer_mbox(0, "cpuperf: bias -35000 -> 0 mC");
    drain();
    qrcmd_send("cpuperf bias 0x7fffffff");
    CHECK_EQ((s64)mbox.req_arg[0], 0x7fffffff);
    answer_mbox(0, "cpuperf: bias refused");
    drain();
}

TEST(mon_bias_rejects_bad_numbers)
{
    start();
    CHECK(strstr(qrcmd_out("cpuperf bias"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf bias 1 2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf bias x"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf bias -"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf bias --5"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf bias 0x80000000"), "bad arguments")); /* more than 31 bits of magnitude */
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_cpuperf_start_posts)
{
    start();
    qrcmd_send("cpuperf start");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_START);
    answer_mbox(0, "cpuperf: start requested");
    CHECK(strstr(collect(drain()), "start requested"));
    CHECK(strstr(qrcmd_out("cpuperf start 1"), "bad arguments"));
}

TEST(mon_cpuperf_status_and_gts_stay_on_the_debug_core)
{
    start();
    CHECK(strstr(qrcmd_out("cpuperf"), "cpuperf: not resident"));
    CHECK_EQ(mbox.req_seq, 0);
    CHECK(strstr(qrcmd_out("cpuperf gts on"), "no G-TS")); /* this unit has no CPUPERF_TSENS */
    CHECK(strstr(qrcmd_out("cpuperf gts maybe"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf gts"), "bad arguments"));
    CHECK_EQ(mbox.req_seq, 0);
}

TEST(mon_apsc_posts_the_cluster)
{
    start();
    qrcmd_send("cpuperf apsc off 1");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_APSC_OFF);
    CHECK_EQ(mbox.req_arg[0], 1);
    answer_mbox(0, "cpuperf: apsc c1 psc 0x400102 -> 0xc00102 (APSC off, bit 23 set)");
    CHECK(strstr(collect(drain()), "APSC off"));
    qrcmd_send("cpuperf apsc on 1");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_APSC_ON);
    CHECK_EQ(mbox.req_arg[0], 1);
    answer_mbox(0, "cpuperf: apsc c1 psc 0xc00102 -> 0x400102 (APSC on, bit 23 clear)");
    drain();
    CHECK(strstr(qrcmd_out("cpuperf apsc off"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf apsc on 1 2"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf apsc 1"), "bad arguments"));
}

TEST(mon_unlatch_posts_without_arguments)
{
    start();
    qrcmd_send("cpuperf unlatch");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_UNLATCH);
    answer_mbox(0, "cpuperf: unlatch done");
    CHECK(strstr(collect(drain()), "unlatch done"));
    CHECK(strstr(qrcmd_out("cpuperf unlatch 1"), "bad arguments"));
}

/* under a running guest the main core serves no command (stage IN_UEFI): bias and unlatch go to the mailbox words the guard host reads, and nothing is posted to the request slot */
TEST(mon_bias_and_unlatch_under_a_guest_post_to_the_guard_word)
{
    const char *t;
    u32 seq;

    start();
    mbox.main_stage = DBG_STAGE_IN_UEFI;
    t = qrcmd_out("cpuperf bias 35000");
    CHECK(!strstr(t, "cannot serve"));
    CHECK(strstr(t, "request 1 posted to the guard host"));
    CHECK_EQ(mbox.req_seq, 0);                      /* the main core's slot is untouched */
    CHECK_EQ(cpuperf_greq_seq(mbox.guard_req), 1);
    CHECK_EQ(cpuperf_greq_kind(mbox.guard_req), CPUPERF_GREQ_BIAS);
    CHECK_EQ(cpuperf_greq_val(mbox.guard_req), 35000);
    CHECK(last_is("OK"));
    t = qrcmd_out("cpuperf bias -35000");
    CHECK_EQ(cpuperf_greq_val(mbox.guard_req), -35000);
    CHECK_EQ(cpuperf_greq_seq(mbox.guard_req), 2);
    mbox.guard_ack = cpuperf_greq_pack(2, CPUPERF_GREQ_BIAS, 0);
    t = qrcmd_out("cpuperf unlatch");
    CHECK(strstr(t, "unlatch: request 3 posted"));
    CHECK(strstr(t, "previous request 2: done"));
    CHECK_EQ(cpuperf_greq_kind(mbox.guard_req), CPUPERF_GREQ_UNLATCH);
    /* the range limit holds here too; a bad argument still is a bad argument; nothing is stored */
    seq = cpuperf_greq_seq(mbox.guard_req);
    t = qrcmd_out("cpuperf bias 100001");
    CHECK(strstr(t, "refused"));
    CHECK(last_is("E01"));
    CHECK_EQ(cpuperf_greq_seq(mbox.guard_req), seq);
    CHECK(strstr(qrcmd_out("cpuperf bias x"), "bad arguments"));
    CHECK(strstr(qrcmd_out("cpuperf unlatch 1"), "bad arguments"));
    CHECK_EQ(cpuperf_greq_seq(mbox.guard_req), seq);
}

/* in the main core's own stage the old path stays (it waits for a guard round and reports); the word is not touched */
TEST(mon_bias_in_the_mainloop_stage_still_posts_to_the_main_core)
{
    start();
    qrcmd_send("cpuperf bias 1000");
    CHECK_EQ(mbox.req_cmd, DBG_CMD_CPUPERF_BIAS);
    CHECK_EQ(mbox.guard_req, 0);
    answer_mbox(0, "cpuperf: bias 0 -> 1000 mC");
    drain();
}
