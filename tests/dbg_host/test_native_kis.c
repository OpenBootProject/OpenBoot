// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* native_kis_core.c: the policy of the native KIS service. Where the sideload window is mapped in dart-rsm, when a publish is asked for (a debugusb record, an
 * inherited native port, a record already in the boot baseline) and when the port counts as native for good, and the withdraw before handover and launch. */
#include "dbg_test.h"
#include "dbg/native_kis_core.h"
#include <string.h>

TEST(map_plan_maps_window_minus_stub)
{
    struct native_map m;

    CHECK(native_map_plan(0x100065ec000ULL, 0x4000000ULL, &m) == NULL);
    CHECK_EQ(m.iova, 0x10800000000ULL);
    CHECK_EQ(m.phys, 0x100065ec000ULL);
    CHECK_EQ(m.len, 0x3ffc000ULL);
}

TEST(map_plan_refuses_without_filling)
{
    static const struct { u64 base, size; } bad[] = {
        { 0x100065ec000ULL, 0 },
        { 0x100065ec100ULL, 0x4000000ULL },
        { 0x100065ec000ULL, 0x400000ULL },
    };

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        struct native_map m = { 1, 1, 1 };
        struct native_map zero = { 0, 0, 0 };

        CHECK(native_map_plan(bad[i].base, bad[i].size, &m) != NULL);
        CHECK_MEM(&m, &zero, sizeof(m));
    }
}

TEST(record_before_ready_waits_then_publishes_on_ready)
{
    struct native_kis n = { 0 };

    CHECK_EQ(native_step(&n, NEV_RECORD), NACT_NONE);
    CHECK_EQ(n.st, NATIVE_WANTED);
    CHECK(n.latched);
    CHECK_EQ(native_step(&n, NEV_READY), NACT_PUBLISH);
    CHECK_EQ(native_step(&n, NEV_PUBLISH_OK), NACT_NONE);
    CHECK_EQ(n.st, NATIVE_PUBLISHED);
}

TEST(ready_then_record_publishes_at_once)
{
    struct native_kis n = { 0 };

    CHECK_EQ(native_step(&n, NEV_READY), NACT_NONE);
    CHECK_EQ(n.st, NATIVE_OFF);
    CHECK_EQ(native_step(&n, NEV_RECORD), NACT_PUBLISH);
}

TEST(boot_record_publishes_but_does_not_latch)
{
    struct native_kis n = { 0 };

    native_step(&n, NEV_READY);
    CHECK_EQ(native_step(&n, NEV_BOOT_RECORD), NACT_PUBLISH);
    CHECK(native_gadget_allowed(&n));
}

TEST(inherited_publishes_without_record_and_latches)
{
    struct native_kis n = { 0 };

    native_step(&n, NEV_READY);
    CHECK_EQ(native_step(&n, NEV_INHERITED), NACT_PUBLISH);
    CHECK(!native_gadget_allowed(&n));
}

TEST(record_again_republishes_when_published)
{
    struct native_kis n = { 0 };

    native_step(&n, NEV_READY);
    native_step(&n, NEV_RECORD);
    native_step(&n, NEV_PUBLISH_OK);
    CHECK_EQ(native_step(&n, NEV_RECORD), NACT_PUBLISH);
    native_step(&n, NEV_PUBLISH_OK);
    CHECK_EQ(n.publishes, 2);
}

TEST(failure_counts_and_new_record_retries)
{
    struct native_kis n = { 0 };

    native_step(&n, NEV_READY);
    native_step(&n, NEV_RECORD);
    CHECK_EQ(native_step(&n, NEV_PUBLISH_FAIL), NACT_NONE);
    CHECK_EQ(n.st, NATIVE_FAILED);
    CHECK_EQ(n.fails, 1);
    CHECK_EQ(native_step(&n, NEV_RECORD), NACT_PUBLISH);
}

TEST(handover_withdraws_and_nothing_publishes_after)
{
    struct native_kis n = { 0 };

    native_step(&n, NEV_READY);
    native_step(&n, NEV_RECORD);
    native_step(&n, NEV_PUBLISH_OK);
    CHECK_EQ(native_step(&n, NEV_HANDOVER), NACT_WITHDRAW);
    CHECK_EQ(n.st, NATIVE_WITHDRAWN);
    CHECK_EQ(native_step(&n, NEV_RECORD), NACT_NONE);
    CHECK_EQ(native_step(&n, NEV_READY), NACT_NONE);
    CHECK_EQ(native_step(&n, NEV_INHERITED), NACT_NONE);
}

TEST(launch_withdraws)
{
    struct native_kis n = { 0 };

    native_step(&n, NEV_RECORD);
    CHECK_EQ(native_step(&n, NEV_LAUNCH), NACT_WITHDRAW);
}

TEST(off_handover_is_none)
{
    struct native_kis n = { 0 };

    CHECK_EQ(native_step(&n, NEV_HANDOVER), NACT_NONE);
    CHECK_STR(native_state_name(n.st), "off");
}

TEST(posted_events_are_a_mask_a_stale_boot_record_does_not_hide_inherited)
{
    struct native_kis n = { 0 };
    u32 mask = 0;

    mask |= native_ev_bit(NEV_INHERITED);
    mask |= native_ev_bit(NEV_BOOT_RECORD); /* posted after, before the debug core took the first */
    CHECK_EQ(native_ev_bit(NEV_READY), 0u); /* only the three events the main core posts have a bit */
    CHECK_EQ(native_events(&n, mask), NACT_NONE);
    CHECK(n.latched);
    CHECK_EQ(n.st, NATIVE_WANTED);
    CHECK(!native_gadget_allowed(&n));
    /* the same mask applied once the window is ready publishes, in whichever order the events were posted */
    n = (struct native_kis){ .ready = true };
    CHECK_EQ(native_events(&n, native_ev_bit(NEV_BOOT_RECORD) | native_ev_bit(NEV_INHERITED)), NACT_PUBLISH);
    CHECK(n.latched);
    CHECK_EQ(native_events(&n, 0), NACT_NONE);
}

TEST(aborted_handover_rearms_a_withdrawn_service_and_only_that)
{
    struct native_kis n = { 0 };

    CHECK_EQ(native_rearm(&n), NACT_NONE); /* off stays off */
    native_step(&n, NEV_READY);
    native_step(&n, NEV_INHERITED);
    native_step(&n, NEV_PUBLISH_OK);
    CHECK_EQ(native_rearm(&n), NACT_NONE); /* published stays published */
    CHECK_EQ(native_step(&n, NEV_HANDOVER), NACT_WITHDRAW);
    CHECK_EQ(native_rearm(&n), NACT_PUBLISH);
    CHECK_EQ(n.st, NATIVE_WANTED);
    CHECK(n.latched && !native_gadget_allowed(&n));
    n = (struct native_kis){ .st = NATIVE_WITHDRAWN, .latched = true };
    CHECK_EQ(native_rearm(&n), NACT_NONE); /* window not ready: wanted, published on READY */
    CHECK_EQ(n.st, NATIVE_WANTED);
    CHECK_EQ(native_step(&n, NEV_READY), NACT_PUBLISH);
}

TEST(rc_name_says_a_publish_refused_for_a_launching_main_core)
{
    CHECK_STR(native_rc_name(NATIVE_E_LAUNCHING), "main core is launching, publish refused");
}

TEST(host_attached_follows_native_not_the_gadget)
{
    struct native_kis n = { 0 };

    CHECK(!native_host_attached(&n, NWHY_NONE));
    native_step(&n, NEV_READY);
    native_step(&n, NEV_BOOT_RECORD);
    native_step(&n, NEV_PUBLISH_OK);
    CHECK_EQ(n.st, NATIVE_PUBLISHED);
    CHECK(!n.latched);
    CHECK(native_host_attached(&n, NWHY_NONE)); /* published without a latch counts */
    native_step(&n, NEV_RECORD);
    CHECK(n.latched);
    CHECK(native_host_attached(&n, NWHY_NONE));
    CHECK(native_host_attached(&n, NWHY_LAUNCH)); /* the guest registers obhid after the launch withdraw */
    CHECK(!native_host_attached(&n, NWHY_HANDOVER)); /* the handover withdraw clears it */
}
