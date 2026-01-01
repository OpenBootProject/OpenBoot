// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* hold_ondemand_core.c: what a reading of hpm0 0x4d does to a boot whose hold verdict was DARK. A debugusb record (new, or already there at the first look with the plug bit
 * set) asks for the debug core once; nothing else does; a session that is up, a failed start, a launch that began and a boot that was never dark are left alone. The start itself
 * (smp_reclaim_dbg, dbg_prepare_late) and the register reads are glue and hardware. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "dbg/native_kis_core.h"
#include "hold_ondemand_core.h"

/* the 0x4d records of the hardware logs (2026-11-13): byte 0 seq/sop/n, then w0, w1 little-endian */
static const u8 REC_DEBUGUSB[9] = {0x22, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x01};
static const u8 REC_SERIAL[9] = {0x22, 0x12, 0x80, 0xac, 0x05, 0x06, 0x03, 0x84, 0x01};
static const u8 REC_EXIT[9] = {0x42, 0x12, 0x80, 0xac, 0x05, 0x06, 0x46, 0x82, 0x03};
static const u8 REC_EMPTY[9] = {0};

static struct od waiting(void)
{
    struct od o;
    struct od_boot b = {.verdict = HOLD_DARK, .core_reclaimable = true, .hpm_open = true};

    od_init(&o, &b);
    return o;
}

static const struct od_env CAN = {.core_reclaimable = true};
static const struct od_env CANNOT = {.core_reclaimable = false};

TEST(a_dark_boot_with_a_released_core_and_hpm_watches) {
    struct od o = waiting();

    CHECK_EQ(o.st, OD_WAIT);
    CHECK_EQ(o.why, OD_WHY_NONE);
    CHECK_EQ(o.nev, -1);
    CHECK_EQ(o.seen + o.later + o.starts, 0);
}

TEST(every_other_boot_is_off_with_its_reason) {
    struct od o;
    struct od_boot b;

    b = (struct od_boot){.verdict = HOLD_DEBUG, .core_reclaimable = true, .hpm_open = true};
    od_init(&o, &b);
    CHECK_EQ(o.st, OD_OFF);
    CHECK_EQ(o.why, OD_WHY_NOT_DARK);
    b = (struct od_boot){.verdict = HOLD_HELD, .core_reclaimable = true, .hpm_open = true};
    od_init(&o, &b);
    CHECK_EQ(o.why, OD_WHY_NOT_DARK);
    b = (struct od_boot){.verdict = HOLD_DARK, .core_reclaimable = false, .hpm_open = true};
    od_init(&o, &b);
    CHECK_EQ(o.st, OD_OFF);
    CHECK_EQ(o.why, OD_WHY_NO_CORE);
    b = (struct od_boot){.verdict = HOLD_DARK, .core_reclaimable = true, .hpm_open = false};
    od_init(&o, &b);
    CHECK_EQ(o.st, OD_OFF);
    CHECK_EQ(o.why, OD_WHY_NO_HPM);
    /* the verdict comes first: a debug hold with no hpm says "not dark", not "no hpm" */
    b = (struct od_boot){.verdict = HOLD_DEBUG, .core_reclaimable = false, .hpm_open = false};
    od_init(&o, &b);
    CHECK_EQ(o.why, OD_WHY_NOT_DARK);
}

TEST(an_off_watch_ignores_every_record) {
    struct od o;
    struct od_boot b = {.verdict = HOLD_DEBUG, .core_reclaimable = true, .hpm_open = true};

    od_init(&o, &b);
    CHECK(!od_record(&o, HPM_VDM_CHANGED, hpm_vdm_tag(REC_DEBUGUSB, 9), true));
    CHECK(!od_record(&o, HPM_VDM_BASELINE, hpm_vdm_tag(REC_DEBUGUSB, 9), true));
    CHECK_EQ(o.st, OD_OFF);
    CHECK_EQ(o.seen + o.later, 0);
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE);
}

TEST(the_fixture_records_carry_the_tags_the_rules_look_for) {
    CHECK_STR(hpm_vdm_tag(REC_DEBUGUSB, 9), "debugusb");
    CHECK_STR(hpm_vdm_tag(REC_SERIAL, 9), "serial");
    CHECK_STR(hpm_vdm_tag(REC_EXIT, 9), "debugusb-exit");
    CHECK(hpm_vdm_tag(REC_EMPTY, 9) == NULL);
}

TEST(a_changed_debugusb_record_is_the_request) {
    struct od o = waiting();

    CHECK(od_record(&o, HPM_VDM_CHANGED, hpm_vdm_tag(REC_DEBUGUSB, 9), true));
    CHECK_EQ(o.st, OD_REQUESTED);
    CHECK_EQ(o.nev, NEV_RECORD);
    CHECK_EQ(o.seen, 1);
}

TEST(the_plug_bit_does_not_matter_for_a_changed_record_only_a_baseline_one_needs_it) {
    struct od o = waiting();

    CHECK(od_record(&o, HPM_VDM_CHANGED, hpm_vdm_tag(REC_DEBUGUSB, 9), false)); /* a new record came through the cable: the cable was there */
    CHECK_EQ(o.nev, NEV_RECORD);
}

TEST(a_baseline_record_needs_the_plug_and_is_posted_as_a_boot_record) {
    struct od o = waiting();

    CHECK(!od_record(&o, HPM_VDM_BASELINE, hpm_vdm_tag(REC_DEBUGUSB, 9), false)); /* stale: a record from before the cable went out */
    CHECK_EQ(o.st, OD_WAIT);
    CHECK_EQ(o.seen, 0);
    CHECK(od_record(&o, HPM_VDM_BASELINE, hpm_vdm_tag(REC_DEBUGUSB, 9), true)); /* sent between the hold window and the main loop's first look */
    CHECK_EQ(o.st, OD_REQUESTED);
    CHECK_EQ(o.nev, NEV_BOOT_RECORD);
}

TEST(no_other_record_and_no_unchanged_reading_is_a_request) {
    const u8 *others[] = {REC_SERIAL, REC_EXIT, REC_EMPTY};
    const char *tags[4];
    struct od o = waiting();

    for (unsigned i = 0; i < 3; i++)
        tags[i] = hpm_vdm_tag(others[i], 9);
    tags[3] = hpm_vdm_tag(REC_DEBUGUSB, 9);
    for (unsigned i = 0; i < 3; i++)
        for (unsigned ev = HPM_VDM_NONE; ev <= HPM_VDM_CHANGED; ev++)
            for (unsigned plug = 0; plug < 2; plug++)
                CHECK(!od_record(&o, (enum hpm_vdm_ev)ev, tags[i], plug));
    for (unsigned plug = 0; plug < 2; plug++)
        CHECK(!od_record(&o, HPM_VDM_NONE, tags[3], plug)); /* the same record read again */
    CHECK(!od_record(&o, HPM_VDM_CHANGED, NULL, true));
    CHECK_EQ(o.st, OD_WAIT);
    CHECK_EQ(o.seen + o.later, 0);
}

TEST(the_request_starts_the_core_once) {
    struct od o = waiting();

    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE); /* nothing pending */
    CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_START);
    CHECK_EQ(o.starts, 1);
    CHECK_EQ(o.st, OD_REQUESTED);                /* until the start answers */
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE); /* the main loop comes round again while the start is running or its answer not yet taken */
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE);
    CHECK_EQ(o.starts, 1);
    od_started(&o, true);
    CHECK_EQ(o.st, OD_UP);
    CHECK_EQ(o.why, OD_WHY_NONE);
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE);
    CHECK_EQ(o.starts, 1);
}

TEST(a_second_record_before_the_start_is_one_request) {
    struct od o = waiting();

    CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    CHECK(!od_record(&o, HPM_VDM_CHANGED, "debugusb", true)); /* macvdmtool sent it twice, or the M1 retried */
    CHECK_EQ(o.seen, 1);
    CHECK_EQ(o.later, 1);
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_START);
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE);
    CHECK_EQ(o.starts, 1);
}

TEST(a_session_that_is_up_is_left_alone) {
    struct od o = waiting();

    CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_START);
    od_started(&o, true);
    for (unsigned i = 0; i < 5; i++) {
        CHECK(!od_record(&o, HPM_VDM_CHANGED, "debugusb", true)); /* the M1 reconnects: the native service gets it through usb_reconnect_vdm_seen, not from here */
        CHECK(!od_record(&o, HPM_VDM_BASELINE, "debugusb", true));
        CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE);
    }
    CHECK_EQ(o.st, OD_UP);
    CHECK_EQ(o.starts, 1);
    CHECK_EQ(o.later, 10);
    CHECK_EQ(o.seen, 1);
}

TEST(a_failed_start_is_not_retried) {
    struct od o = waiting();

    CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_START);
    od_started(&o, false);
    CHECK_EQ(o.st, OD_FAILED);
    CHECK_EQ(o.why, OD_WHY_START_FAIL);
    CHECK(!od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE);
    CHECK_EQ(o.starts, 1);
    CHECK_EQ(o.later, 1);
}

TEST(a_core_that_started_in_the_meantime_is_refused_not_started) {
    struct od o = waiting();

    CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    CHECK_EQ(od_service(&o, &CANNOT), OD_ACT_NONE); /* a launch began, started the secondaries and returned to the menu */
    CHECK_EQ(o.st, OD_FAILED);
    CHECK_EQ(o.why, OD_WHY_STARTED);
    CHECK_EQ(o.starts, 0);
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_NONE);
    CHECK_EQ(o.starts, 0);
}

TEST(a_core_that_goes_away_while_waiting_is_noticed_at_the_request_not_before) {
    struct od o = waiting();

    CHECK_EQ(od_service(&o, &CANNOT), OD_ACT_NONE); /* no request yet: nothing is decided, the watch stays live */
    CHECK_EQ(o.st, OD_WAIT);
    CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    CHECK_EQ(od_service(&o, &CAN), OD_ACT_START); /* the glue asks again at each pass: it is taken as it is then */
}

TEST(od_started_without_a_pending_start_changes_nothing) {
    struct od o = waiting();

    od_started(&o, true);
    CHECK_EQ(o.st, OD_WAIT);
    CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
    od_started(&o, true); /* REQUESTED but the START was never handed out */
    CHECK_EQ(o.st, OD_REQUESTED);
}

/* every state x every reading: the START action comes only from REQUESTED, once, and UP / FAILED / OFF never move back to WAIT or REQUESTED */
TEST(the_transitions_are_one_way) {
    for (unsigned from = OD_OFF; from <= OD_FAILED; from++)
        for (unsigned ev = HPM_VDM_NONE; ev <= HPM_VDM_CHANGED; ev++)
            for (unsigned plug = 0; plug < 2; plug++)
                for (unsigned tag = 0; tag < 4; tag++) {
                    const char *tags[4] = {NULL, "serial", "debugusb-exit", "debugusb"};
                    struct od o = waiting();
                    enum od_state before;
                    bool req;

                    if (from == OD_REQUESTED) {
                        CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
                    } else if (from == OD_UP || from == OD_FAILED) {
                        CHECK(od_record(&o, HPM_VDM_CHANGED, "debugusb", true));
                        CHECK_EQ(od_service(&o, &CAN), OD_ACT_START);
                        od_started(&o, from == OD_UP);
                    } else if (from == OD_OFF) {
                        struct od_boot b = {.verdict = HOLD_DEBUG};

                        od_init(&o, &b);
                    }
                    CHECK_EQ(o.st, from);
                    before = o.st;
                    req = od_record(&o, (enum hpm_vdm_ev)ev, tags[tag], plug);
                    if (before != OD_WAIT) {
                        CHECK(!req);
                        CHECK_EQ(o.st, before);
                    }
                }
}

TEST(the_names_are_there_for_every_state_and_reason) {
    for (unsigned s = OD_OFF; s <= OD_FAILED; s++)
        CHECK(strcmp(od_state_name((enum od_state)s), "?") != 0);
    for (unsigned w = OD_WHY_NONE; w <= OD_WHY_START_FAIL; w++)
        CHECK(strcmp(od_why_name((enum od_why)w), "?") != 0);
    CHECK_STR(od_why_name(OD_WHY_NONE), "");
}
