// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usb_reconnect_core.c: when a Type-C re-attach asks the debug core for one reconnect: the plug-in or a later port-up change of the same episode, never for a
 * configured session on a link in U0, never after a bus reset or a restart since the attach, at most once an episode, and the lines. The mailbox request and the
 * debug core's answer are glue and dwc3_reconnect (test_dwc3_evlog.c); the hardware shows the rest. */
#include <stdio.h>
#include <string.h>
#include "dbg_test.h"
#include "dbg/dbg_dwc3.h"
#include "usb_reconnect_core.h"

/* Readings of hpm0's port (the bytes of the hardware log, 2026-11-13). */
static struct hpm_port port(const char *status, const char *data)
{
    struct hpm_port p;

    memset(&p, 0, sizeof p);
    for (int i = 0; i < 5; i++) {
        unsigned v;

        sscanf(status + 2 * i, "%2x", &v);
        p.status[i] = (u8)v;
        sscanf(data + 2 * i, "%2x", &v);
        p.data[i] = (u8)v;
    }
    memcpy(p.mode, "APP ", 4);
    return p;
}

static struct hpm_port unplugged(void) { return port("0000001000", "0000000000"); }
static struct hpm_port usb3(void) { return port("0db0001000", "f100008000"); }
static struct hpm_port usb2(void) { return port("0db20c1000", "9100809800"); }
static struct hpm_port cc_only(void) { return port("0db0001000", "0000000000"); }

static struct usb_link_view view(u8 link, bool configured)
{
    return (struct usb_link_view){.up = true, .configured = configured, .link = link, .resets = 1, .restarts = 1};
}

TEST(the_fixture_ports_decode_as_the_log_says) {
    struct hpm_fields f;
    struct hpm_port p = unplugged();

    hpm_decode(&p, &f);
    CHECK(!f.plug);
    p = usb2();
    hpm_decode(&p, &f);
    CHECK(f.plug && f.usb2);
    p = cc_only();
    hpm_decode(&p, &f);
    CHECK(f.plug && !f.usb2 && !f.usb3);
}

TEST(a_plug_in_while_the_link_is_suspended_asks_once_with_the_cause) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true); /* the session is open, the link suspended: the hardware case */
    struct hpm_port a = unplugged(), b = usb3(), c = usb2();
    char line[160];

    CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_PLUG_IN);
    usb_reconnect_format(line, sizeof line, USB_RC_PLUG_IN, &b, &v);
    CHECK_STR(line, "reconnect requested: Type-C re-attach while link U3 (hpm)");
    CHECK_EQ(r.requests, 1);
    /* the same attach goes on: USB3 then USB2+TBT, and the latch holds */
    CHECK_EQ(usb_reconnect_port(&r, &b, &c, &v), USB_RC_NONE);
    CHECK_EQ(r.requests, 1);
}

TEST(the_hardware_sequence_of_the_replug_gives_one_request) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);
    struct hpm_port gone = unplugged(), gone2 = port("0000005000", "0000000000"), p3 = usb3(), p2 = usb2();
    u32 asked = 0;

    /* no plug (status 5000), no plug (1000), USB3, USB2+TBT, as the screen logged it */
    asked += usb_reconnect_port(&r, &p2, &gone2, &v) != USB_RC_NONE;
    asked += usb_reconnect_port(&r, &gone2, &gone, &v) != USB_RC_NONE;
    asked += usb_reconnect_port(&r, &gone, &p3, &v) != USB_RC_NONE;
    asked += usb_reconnect_port(&r, &p3, &p2, &v) != USB_RC_NONE;
    CHECK_EQ(asked, 1);
}

TEST(a_live_session_on_a_link_in_u0_is_never_restarted_and_the_plug_in_says_why) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U0, true);
    struct hpm_port a = unplugged(), b = usb3(), c = usb2();

    CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_NONE);
    CHECK_EQ(r.skip, USB_RC_SKIP_LIVE);
    CHECK_EQ(usb_reconnect_port(&r, &b, &c, &v), USB_RC_NONE); /* still live at the port-up change: nothing, and not reported again */
    CHECK_EQ(r.skip, USB_RC_SKIP_NONE);
    CHECK_EQ(r.requests, 0);
}

TEST(a_link_that_is_not_in_u0_or_has_no_session_is_not_live) {
    static const u8 links[] = {DWC3_LINK_STATE_U2, DWC3_LINK_STATE_U3, DWC3_LINK_STATE_RX_DET, DWC3_LINK_STATE_RESUME};

    for (size_t i = 0; i < sizeof links; i++) {
        struct usb_reconnect r = {0};
        struct usb_link_view v = view(links[i], true);
        struct hpm_port a = unplugged(), b = cc_only();

        CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_PLUG_IN);
    }
    {
        struct usb_reconnect r = {0};
        struct usb_link_view v = view(DWC3_LINK_STATE_U0, false); /* U0 and nothing configured: the host never finished */
        struct hpm_port a = unplugged(), b = cc_only();

        CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_PLUG_IN);
    }
}

TEST(a_plug_in_declined_because_the_link_looked_live_asks_at_the_port_up_change_when_the_link_has_gone_quiet) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U0, true);
    struct hpm_port a = unplugged(), b = cc_only(), c = usb2();
    char line[160];

    CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_NONE);
    v.link = DWC3_LINK_STATE_U3; /* the link-state event arrived meanwhile */
    CHECK_EQ(usb_reconnect_port(&r, &b, &c, &v), USB_RC_PORT_UP);
    usb_reconnect_format(line, sizeof line, USB_RC_PORT_UP, &c, &v);
    CHECK_STR(line, "reconnect requested: Type-C port up (USB2) with no bus reset since the attach, link U3 (hpm)");
}

TEST(a_port_change_without_data_does_not_ask_at_the_later_trigger) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U0, true);
    struct hpm_port a = unplugged(), b = cc_only(), c = port("0db0001100", "0000000000");

    CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_NONE);
    v.link = DWC3_LINK_STATE_U3;
    CHECK_EQ(usb_reconnect_port(&r, &b, &c, &v), USB_RC_NONE); /* still CC-only */
}

TEST(a_bus_reset_or_a_restart_since_the_attach_means_the_attach_is_served) {
    struct hpm_port a = unplugged(), b = cc_only(), c = usb2();

    for (int what = 0; what < 2; what++) {
        struct usb_reconnect r = {0};
        struct usb_link_view v = view(DWC3_LINK_STATE_U0, true);

        CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_NONE); /* live at the plug-in */
        v.link = DWC3_LINK_STATE_U3;
        if (what)
            v.restarts++;
        else
            v.resets++;
        CHECK_EQ(usb_reconnect_port(&r, &b, &c, &v), USB_RC_NONE);
        CHECK_EQ(r.requests, 0);
    }
}

TEST(a_second_attach_gets_its_own_request_and_an_unplug_opens_the_latch) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);
    struct hpm_port a = unplugged(), b = usb3();

    CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_PLUG_IN);
    CHECK_EQ(usb_reconnect_port(&r, &b, &a, &v), USB_RC_NONE);
    CHECK(!r.episode);
    CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_PLUG_IN);
    CHECK_EQ(r.requests, 2);
    CHECK_EQ(r.episodes, 2);
}

TEST(a_port_that_was_plugged_before_any_attach_was_seen_is_left_alone) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);
    struct hpm_port b = usb3(), c = usb2();

    CHECK_EQ(usb_reconnect_port(&r, &b, &c, &v), USB_RC_NONE);
    CHECK_EQ(r.requests, 0);
}

TEST(no_debug_core_a_dark_boot_or_a_pending_restart_ask_for_nothing) {
    struct hpm_port a = unplugged(), b = usb3();
    char line[160];

    for (int what = 0; what < 3; what++) {
        struct usb_reconnect r = {0};
        struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);

        if (what == 0)
            v.up = false;
        else if (what == 1)
            v.dark = true;
        else
            v.restart_pending = true;
        CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_NONE);
        CHECK_EQ(r.skip, what == 0 ? USB_RC_SKIP_DOWN : what == 1 ? USB_RC_SKIP_DARK : USB_RC_SKIP_PENDING);
        CHECK(!r.requested);
        CHECK(usb_reconnect_format_skip(line, sizeof line, r.skip, &v) > 10);
    }
}

TEST(the_skip_line_for_a_live_session_names_the_link) {
    struct usb_link_view v = view(DWC3_LINK_STATE_U0, true);
    char line[160];

    usb_reconnect_format_skip(line, sizeof line, USB_RC_SKIP_LIVE, &v);
    CHECK_STR(line, "Type-C re-attach, no reconnect: link U0 with a session open");
}

TEST(a_new_debugusb_record_asks_once_whatever_the_link_state_even_a_live_session) {
    struct usb_link_view v = view(DWC3_LINK_STATE_U0, true); /* the VDM glitches the lines before the link state shows it */
    struct usb_reconnect r = {0};
    char line[160];

    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "debugusb", &v), USB_RC_VDM);
    CHECK_EQ(r.vdm_requests, 1);
    CHECK_EQ(r.vdm_skip, USB_RC_SKIP_NONE);
    usb_reconnect_format_vdm(line, sizeof line, &v);
    CHECK_STR(line, "reconnect requested: debug-USB VDM while link U0, session open (hpm)");
    v = view(DWC3_LINK_STATE_U3, false);
    usb_reconnect_format_vdm(line, sizeof line, &v);
    CHECK_STR(line, "reconnect requested: debug-USB VDM while link U3 (hpm)");
    /* an unchanged reading is not a new record; the next new record is another request (no episode latch) */
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_NONE, "debugusb", &v), USB_RC_NONE);
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "debugusb", &v), USB_RC_VDM);
    CHECK_EQ(r.vdm_requests, 2);
}

TEST(only_a_changed_debugusb_reading_is_a_request_never_the_baseline_or_another_tag) {
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);
    struct usb_reconnect r = {0};

    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_BASELINE, "debugusb", &v), USB_RC_NONE); /* the boot reading */
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "serial", &v), USB_RC_NONE);
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "debugusb-exit", &v), USB_RC_NONE);
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "reboot", &v), USB_RC_NONE);
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, NULL, &v), USB_RC_NONE);
    CHECK_EQ(r.vdm_requests, 0);
    CHECK_EQ(r.vdm_skips, 0);
}

TEST(a_debugusb_record_is_declined_with_a_reason_when_the_debug_core_is_down_dark_or_restarting) {
    char line[160];

    for (int what = 0; what < 3; what++) {
        struct usb_reconnect r = {0};
        struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);

        if (what == 0)
            v.up = false;
        else if (what == 1)
            v.dark = true;
        else
            v.restart_pending = true;
        CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "debugusb", &v), USB_RC_NONE);
        CHECK_EQ(r.vdm_skip, what == 0 ? USB_RC_SKIP_DOWN : what == 1 ? USB_RC_SKIP_DARK : USB_RC_SKIP_PENDING);
        CHECK_EQ(r.vdm_skips, 1);
        CHECK_EQ(r.vdm_requests, 0);
        usb_reconnect_format_vdm_skip(line, sizeof line, r.vdm_skip);
        CHECK(!strncmp(line, "debug-USB VDM, no reconnect: ", 29));
    }
}

TEST(vdm_declined_when_native) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);

    v.native = true;
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "debugusb", &v), USB_RC_NONE);
    CHECK_EQ(r.vdm_skip, USB_RC_SKIP_NATIVE);
    CHECK_EQ(r.vdm_skips, 1);
    CHECK_EQ(r.vdm_requests, 0);
}

TEST(typec_reattach_declined_when_native) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);
    struct hpm_port a = unplugged(), b = usb3();

    v.native = true;
    CHECK_EQ(usb_reconnect_port(&r, &a, &b, &v), USB_RC_NONE);
    CHECK_EQ(r.skip, USB_RC_SKIP_NATIVE);
    CHECK_EQ(r.requests, 0);
    CHECK(!r.requested);
}

TEST(vdm_with_debug_core_down_requests_nothing) {
    struct usb_reconnect r = {0};
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);

    v.up = false;
    v.native = true; /* a latch the dead core cannot have, read stale: the reason stays "not running" */
    CHECK_EQ(usb_reconnect_vdm(&r, HPM_VDM_CHANGED, "debugusb", &v), USB_RC_NONE);
    CHECK_EQ(r.vdm_skip, USB_RC_SKIP_DOWN);
    CHECK_EQ(r.vdm_requests, 0);
}

TEST(skip_native_text) {
    struct usb_link_view v = view(DWC3_LINK_STATE_U3, true);
    char line[160];

    usb_reconnect_format_vdm_skip(line, sizeof line, USB_RC_SKIP_NATIVE);
    CHECK_STR(line, "debug-USB VDM, no reconnect: native KIS");
    usb_reconnect_format_skip(line, sizeof line, USB_RC_SKIP_NATIVE, &v);
    CHECK_STR(line, "Type-C re-attach, no reconnect: native KIS");
}
