// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* W3 part B2: the external displays of the full display path (core/agx_xdisp.c): connect / disconnect from PROBE(d), the mode filter, the SET_MODE rules and their
 * ceiling, the EDID, the slot plan, the VidPN path rule, display 0 untouched. Time is an argument: no test sleeps. */
#include <string.h>
#include "agx_test.h"
#include "agx_xdisp.h"

/* a PROBE(d) answer as EL2 gives it, decoded */
static struct agx_dflip_xprobe pr(uint32_t state, uint32_t w, uint32_t h, uint32_t hz, uint32_t mm, uint32_t gen)
{
    struct agx_dflip_xprobe p;

    memset(&p, 0, sizeof p);
    p.state = state;
    p.attached = state >= AGX_DFLIP_XS_ATTACHED && state != AGX_DFLIP_XS_DEAD;
    p.linked = state == AGX_DFLIP_XS_LINKED || state == AGX_DFLIP_XS_MODESET;
    p.modeset = state == AGX_DFLIP_XS_MODESET;
    p.dead = state == AGX_DFLIP_XS_DEAD;
    p.link_stage = p.linked ? AGX_DFLIP_LK_LINKED : AGX_DFLIP_LK_IDLE;
    p.w = w;
    p.h = h;
    p.hz = hz;
    p.mm_stage = mm;
    p.mode_gen = gen;
    p.nslots = 8;
    p.home_slot = 7;
    return p;
}

static struct agx_dflip_xprobe set1080(uint32_t gen)
{
    return pr(AGX_DFLIP_XS_MODESET, 1920, 1080, 60, AGX_DFLIP_MM_SET, gen);
}

static struct agx_dflip_xprobe linked(uint32_t mm)
{
    return pr(AGX_DFLIP_XS_LINKED, 0, 0, 0, mm, 0);
}

static void line_of(const struct agx_xdisp_act *a, char *buf, uint32_t cap)
{
    agx_xdisp_log_line(a, buf, cap);
}

TEST(xdisp_mode_filter_is_what_the_driver_can_carry_not_one_size)
{
    /* the monitor's modes: 1080p, 4K and 5K at up to the cap pass; the refresh cap, the 64 MiB slot and the minimum refuse */
    CHECK(agx_xdisp_mode_ok(1920, 1080, 60));
    CHECK(agx_xdisp_mode_ok(1920, 1080, 59));
    CHECK(agx_xdisp_mode_ok(3840, 2160, 60));
    CHECK(agx_xdisp_mode_ok(5120, 2880, 60)); /* 56 MiB fits the 64 MiB slot */
    CHECK(agx_xdisp_mode_ok(1920, 1200, 30));
    CHECK(!agx_xdisp_mode_ok(1920, 1080, 121));
    CHECK(agx_xdisp_mode_ok(1920, 1080, 61));   /* MODE120: the cap is the highest refresh the sink lists (120), not the default request's 60 */
    CHECK(agx_xdisp_mode_ok(1920, 1080, 120));
    CHECK(agx_xdisp_mode_ok(5120, 2880, 120));
    CHECK(!agx_xdisp_mode_ok(5120, 2880, 144));
    CHECK(!agx_xdisp_mode_ok(1920, 1080, 20));
    CHECK(!agx_xdisp_mode_ok(1920, 1080, 0x10000));
    CHECK(!agx_xdisp_mode_ok(6016, 3384, 60));   /* 81.5 MB: more than one 64 MiB slot */
    CHECK(!agx_xdisp_mode_ok(0, 1080, 60));
    CHECK(!agx_xdisp_mode_ok(16, 16, 60));
    CHECK(!agx_xdisp_mode_ok(9000, 100, 60));
    /* 16.16 refresh as MODES reports it: 59.94 and 60.00 pass, 60.6 and 23 do not */
    CHECK(agx_xdisp_mode_ok_q16(5120, 2880, (uint32_t)(59.94 * 65536)));
    CHECK(agx_xdisp_mode_ok_q16(5120, 2880, 60u << 16));
    CHECK(agx_xdisp_mode_ok_q16(1920, 1080, (uint32_t)(60.4 * 65536)));
    CHECK(agx_xdisp_mode_ok_q16(5120, 2880, (uint32_t)(120.041 * 65536)));
    CHECK(!agx_xdisp_mode_ok_q16(1920, 1080, (uint32_t)(120.6 * 65536)));
    CHECK(!agx_xdisp_mode_ok_q16(1920, 1080, 23u << 16));
}

TEST(xdisp_connect_when_linked_with_a_mode_set_and_offer_that_mode)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p;
    char l[96];

    agx_xdisp_init(&x);
    p = pr(AGX_DFLIP_XS_ATTACHED, 0, 0, 0, AGX_DFLIP_MM_IDLE, 0); /* attached, no link yet */
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    CHECK(!a.connect && !a.disconnect && !a.set_mode);
    CHECK(!agx_xdisp_child(&x, 1)->connected);
    p = set1080(1);
    agx_xdisp_update(&x, 1, &p, 2000, &a);
    CHECK(a.connect);
    CHECK_EQ(a.d, 1);
    CHECK(agx_xdisp_child(&x, 1)->connected);
    CHECK(agx_xdisp_child(&x, 1)->mode_offered);
    CHECK_EQ(agx_xdisp_child(&x, 1)->w, 1920);
    CHECK_EQ(agx_xdisp_child(&x, 1)->hz, 60);
    CHECK_EQ(agx_xdisp_path_check(&x, 1, 1), AGX_XDISP_PATH_OK);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=1 connect 1920x1080@60");
    agx_xdisp_update(&x, 1, &p, 3000, &a); /* the same answer again: nothing */
    CHECK(!a.connect && !a.disconnect && !a.mode_changed);
    CHECK_EQ(agx_xdisp_child(&x, 1)->n_connect, 1);
    /* a LINKED display without a mode (modeset clear, w h 0) is not connected */
    agx_xdisp_init(&x);
    p = linked(AGX_DFLIP_MM_HPD);
    agx_xdisp_update(&x, 2, &p, 1000, &a);
    CHECK(!a.connect);
    CHECK(!agx_xdisp_child(&x, 2)->connected);
    /* MODESET with w h 0 (a view without the mode word) is not connected either */
    p = pr(AGX_DFLIP_XS_MODESET, 0, 0, 0, AGX_DFLIP_MM_SET, 1);
    agx_xdisp_update(&x, 2, &p, 1100, &a);
    CHECK(!a.connect);
}

TEST(xdisp_a_mode_the_driver_cannot_carry_is_connected_without_a_mode_and_says_so_once)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = pr(AGX_DFLIP_XS_MODESET, 5120, 2880, 144, AGX_DFLIP_MM_SET, 1);
    uint8_t edid[128];
    char l[96];

    agx_xdisp_init(&x);
    agx_xdisp_update(&x, 3, &p, 1000, &a);
    CHECK(a.connect);
    CHECK(agx_xdisp_child(&x, 3)->connected);
    CHECK(!agx_xdisp_child(&x, 3)->mode_offered);
    /* connect and not-offered both happen (a.connect); the one log line is the reason the display has no mode */
    CHECK(a.log == AGX_XDISP_LOG_NOT_OFFERED);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=3 mode 5120x2880@144 not offered");
    agx_xdisp_update(&x, 3, &p, 2000, &a);
    CHECK(a.log == AGX_XDISP_LOG_NONE);
    CHECK_EQ(agx_xdisp_child(&x, 3)->n_not_offered, 1);
    CHECK_EQ(agx_xdisp_path_check(&x, 3, 3), AGX_XDISP_PATH_REFUSED);
    CHECK(!agx_xdisp_edid(edid, 3, 5120, 2880, 144));
    /* 1920x1080 at 121 Hz: not offered either */
    p = pr(AGX_DFLIP_XS_MODESET, 1920, 1080, 121, AGX_DFLIP_MM_SET, 2);
    agx_xdisp_update(&x, 3, &p, 3000, &a);
    CHECK(!agx_xdisp_child(&x, 3)->mode_offered);
    CHECK(a.mode_changed); /* the gen moved while connected */
}

TEST(xdisp_set_mode_is_asked_once_per_linked_edge_when_there_is_no_mode)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p;
    char l[96];

    agx_xdisp_init(&x);
    p = linked(AGX_DFLIP_MM_HPD); /* EL2's own machine runs: do not ask */
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    CHECK(!a.set_mode);
    p = linked(AGX_DFLIP_MM_IDLE); /* idle: automode off or failed to start */
    agx_xdisp_update(&x, 1, &p, 2000, &a);
    CHECK(a.set_mode);
    CHECK_EQ(a.set_w, 0); /* the native request: EL2 picks the monitor's mode, the driver names only the refresh cap */
    CHECK_EQ(a.set_h, 0);
    CHECK_EQ(a.set_hz, AGX_XDISP_NATIVE_HZ_CAP);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=1 SET_MODE 0x0@60 asked");
    agx_xdisp_set_mode_result(&x, 1, 0, 1, 2000, &a);
    CHECK(!a.set_mode);
    agx_xdisp_update(&x, 1, &p, 3000, &a); /* still pending: not asked again */
    CHECK(!a.set_mode);
    p = set1080(1); /* the end is seen */
    agx_xdisp_update(&x, 1, &p, 4000, &a);
    CHECK(a.connect && !a.set_mode);
    CHECK_EQ(agx_xdisp_child(&x, 1)->n_set, 1);
    CHECK_EQ(agx_xdisp_child(&x, 1)->n_set_fail, 0);
    /* the link goes down and comes back: a new edge may ask again */
    p = pr(AGX_DFLIP_XS_ATTACHED, 0, 0, 0, AGX_DFLIP_MM_IDLE, 1);
    agx_xdisp_update(&x, 1, &p, 5000, &a);
    CHECK(a.disconnect);
    p = linked(AGX_DFLIP_MM_IDLE);
    agx_xdisp_update(&x, 1, &p, 6000, &a);
    CHECK(a.set_mode);
}

TEST(xdisp_set_mode_busy_asks_again_a_refusal_ends_the_attempt)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = linked(AGX_DFLIP_MM_IDLE);
    char l[96];

    agx_xdisp_init(&x);
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    CHECK(a.set_mode);
    agx_xdisp_set_mode_result(&x, 1, AGX_DFLIP_E_BUSY, 0, 1000, &a); /* a swap in flight or the machine started meanwhile */
    agx_xdisp_update(&x, 1, &p, 2000, &a);
    CHECK(a.set_mode);
    agx_xdisp_set_mode_result(&x, 1, AGX_DFLIP_E_INVALID, 0, 2000, &a);
    CHECK(a.log == AGX_XDISP_LOG_SET_FAIL);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=1 SET_MODE failed (refused)");
    agx_xdisp_update(&x, 1, &p, 3000, &a); /* once per edge: not again */
    CHECK(!a.set_mode);
    CHECK_EQ(agx_xdisp_child(&x, 1)->n_set_fail, 1);
    /* answered 0 (already set): the next probe shows the mode */
    agx_xdisp_init(&x);
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    agx_xdisp_set_mode_result(&x, 1, 0, 0, 1000, &a);
    p = set1080(1);
    agx_xdisp_update(&x, 1, &p, 1100, &a);
    CHECK(a.connect);
}

TEST(xdisp_set_mode_ceiling_is_2_s_and_a_stale_failed_is_not_the_end)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = linked(AGX_DFLIP_MM_FAILED); /* a failure of EL2's own automode: asking is allowed */
    char l[96];

    agx_xdisp_init(&x);
    agx_xdisp_update(&x, 1, &p, 10000, &a);
    CHECK(a.set_mode);
    agx_xdisp_set_mode_result(&x, 1, 0, 1, 10000, &a);
    agx_xdisp_update(&x, 1, &p, 10500, &a); /* the same stale FAILED: the machine has not run since the ask */
    CHECK(a.log == AGX_XDISP_LOG_NONE);
    p = linked(AGX_DFLIP_MM_COLOR);
    agx_xdisp_update(&x, 1, &p, 11000, &a); /* running */
    CHECK(a.log == AGX_XDISP_LOG_NONE);
    p = linked(AGX_DFLIP_MM_FAILED);
    agx_xdisp_update(&x, 1, &p, 11500, &a); /* ended FAILED: that is the answer, before the ceiling */
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=1 SET_MODE failed (mode machine failed)");
    agx_xdisp_update(&x, 1, &p, 12000, &a);
    CHECK(!a.set_mode); /* once per edge */

    /* no end at all: the ceiling is 2 s after the ask, not before */
    agx_xdisp_init(&x);
    p = linked(AGX_DFLIP_MM_IDLE);
    agx_xdisp_update(&x, 2, &p, 50000, &a);
    CHECK(a.set_mode);
    agx_xdisp_set_mode_result(&x, 2, 0, 1, 50000, &a);
    agx_xdisp_update(&x, 2, &p, 50000 + AGX_XDISP_SET_CEIL_US - 1, &a);
    CHECK(a.log == AGX_XDISP_LOG_NONE);
    agx_xdisp_update(&x, 2, &p, 50000 + AGX_XDISP_SET_CEIL_US, &a);
    CHECK(a.log == AGX_XDISP_LOG_SET_FAIL);
    CHECK_EQ(a.why, AGX_XDISP_WHY_CEILING);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=2 SET_MODE failed (no end within 2 s)");
    agx_xdisp_update(&x, 2, &p, 50000 + 3 * AGX_XDISP_SET_CEIL_US, &a);
    CHECK(!a.set_mode && a.log == AGX_XDISP_LOG_NONE);
    CHECK_EQ(agx_xdisp_child(&x, 2)->n_set_fail, 1);
}

TEST(xdisp_hotplug_disconnect_during_a_flip_reconnect_on_another_dcpext)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p;
    char l[96];

    agx_xdisp_init(&x);
    p = set1080(1);
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    CHECK(a.connect);
    /* the link is released while a flip is in flight: disconnect, the glue stops the flip machine of d = 1 */
    p = pr(AGX_DFLIP_XS_ATTACHED, 0, 0, 0, AGX_DFLIP_MM_IDLE, 1);
    agx_xdisp_update(&x, 1, &p, 2000, &a);
    CHECK(a.disconnect && !a.connect);
    CHECK(!agx_xdisp_child(&x, 1)->connected);
    CHECK_EQ(agx_xdisp_path_check(&x, 1, 1), AGX_XDISP_PATH_REFUSED);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=1 disconnect (link released)");
    agx_xdisp_update(&x, 1, &p, 2100, &a); /* a second probe of the same state: no second disconnect */
    CHECK(!a.disconnect);
    CHECK_EQ(agx_xdisp_child(&x, 1)->n_disconnect, 1);
    /* the monitor comes up on dcpext1: display 2 connects, display 1 stays down */
    p = set1080(1);
    agx_xdisp_update(&x, 2, &p, 3000, &a);
    CHECK(a.connect && a.d == 2);
    CHECK(!agx_xdisp_child(&x, 1)->connected);
    CHECK_EQ(agx_xdisp_path_check(&x, 2, 2), AGX_XDISP_PATH_OK);
    CHECK_EQ(agx_xdisp_path_check(&x, 1, 1), AGX_XDISP_PATH_REFUSED);
    /* and back on display 1 */
    p = set1080(2);
    agx_xdisp_update(&x, 1, &p, 4000, &a);
    CHECK(a.connect && !a.mode_changed);
    CHECK_EQ(agx_xdisp_child(&x, 1)->n_connect, 2);
}

TEST(xdisp_dead_no_answer_and_a_lower_state_from_display_ev_disconnect)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p;
    char l[96];

    agx_xdisp_init(&x);
    p = set1080(1);
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    p = pr(AGX_DFLIP_XS_DEAD, 1920, 1080, 60, AGX_DFLIP_MM_SET, 1);
    agx_xdisp_update(&x, 1, &p, 2000, &a);
    CHECK(a.disconnect);
    CHECK_EQ(a.why, AGX_XDISP_WHY_DEAD);
    CHECK(!agx_xdisp_child(&x, 1)->connected);
    /* a refused PROBE (NO_PIPE and the like) */
    p = set1080(1);
    agx_xdisp_update(&x, 2, &p, 3000, &a);
    agx_xdisp_update(&x, 2, NULL, 4000, &a);
    CHECK(a.disconnect);
    CHECK_EQ(a.why, AGX_XDISP_WHY_NO_ANSWER);
    /* DISPLAY_EV: LINKED again but the mode is gone (the machine restarted): a lower state while connected */
    p = set1080(1);
    agx_xdisp_update(&x, 3, &p, 5000, &a);
    p = linked(AGX_DFLIP_MM_HPD);
    agx_xdisp_update(&x, 3, &p, 5100, &a);
    CHECK(a.disconnect);
    CHECK_EQ(a.why, AGX_XDISP_WHY_STATE);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=3 disconnect (state went down)");
    /* the mask of displays to probe again: bits 1..4 only */
    CHECK_EQ(agx_xdisp_ev_probe_mask(0x1f), 0x1e);
    CHECK_EQ(agx_xdisp_ev_probe_mask(0x80000006u), 0x6);
    CHECK_EQ(agx_xdisp_ev_probe_mask(1), 0);
}

TEST(xdisp_mode_gen_moving_while_connected_asks_for_a_new_flip_machine)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = set1080(1);
    char l[96];

    agx_xdisp_init(&x);
    agx_xdisp_update(&x, 4, &p, 1000, &a);
    CHECK(a.connect && !a.mode_changed);
    p = set1080(2); /* a SET edge that the guest did not see as a disconnect */
    agx_xdisp_update(&x, 4, &p, 2000, &a);
    CHECK(a.mode_changed && !a.connect && !a.disconnect);
    line_of(&a, l, sizeof l);
    CHECK_STR(l, "xdisp: d=4 mode 1920x1080@60 gen 2");
    CHECK_EQ(agx_xdisp_child(&x, 4)->mode_gen, 2);
}

TEST(xdisp_edid_one_dtd_name_openboot_dp_obt_not_apple_checksum)
{
    uint8_t e1[128], e2[128];
    uint32_t i, sum = 0;

    CHECK(agx_xdisp_edid(e1, 1, 1920, 1080, 60));
    CHECK(agx_xdisp_edid(e2, 2, 1920, 1080, 60));
    CHECK_MEM(e1, "\x00\xff\xff\xff\xff\xff\xff\x00", 8);
    /* manufacturer "OBT" = 0x3c54, never Apple's "APP" = 0x0610 */
    CHECK_EQ(e1[8], 0x3c);
    CHECK_EQ(e1[9], 0x54);
    CHECK(!(e1[8] == 0x06 && e1[9] == 0x10));
    CHECK_EQ(e1[18], 1); /* EDID 1.4 */
    CHECK_EQ(e1[19], 4);
    CHECK_EQ(e1[12], 1); /* serial = the display */
    CHECK_EQ(e2[12], 2);
    for (i = 0; i < 128; i++)
        sum += e1[i];
    CHECK_EQ(sum & 0xff, 0);
    sum = 0;
    for (i = 0; i < 128; i++)
        sum += e2[i];
    CHECK_EQ(sum & 0xff, 0);
    CHECK(memcmp(e1, e2, 128) != 0);
    /* DTD 1 at 54: the nominal signal of the mode (core/agx_disp.h blanking 160 x 141): 2080 x 1221 at 60 Hz */
    CHECK_EQ((uint32_t)(e1[54] | (e1[55] << 8)), 2080u * 1221u * 60u / 10000u);
    CHECK_EQ(e1[56] | ((e1[58] >> 4) << 8), 1920);
    CHECK_EQ(e1[57] | ((e1[58] & 0xf) << 8), 160);
    CHECK_EQ(e1[59] | ((e1[61] >> 4) << 8), 1080);
    CHECK_EQ(e1[60] | ((e1[61] & 0xf) << 8), 141);
    CHECK_EQ(e1[71], 0x1e);
    CHECK_EQ(e1[24] & 2, 2); /* the preferred timing is the first DTD */
    CHECK_EQ(e1[21] | e1[22], 0); /* the physical size is not known */
    /* descriptor 2 at 72: the monitor name */
    CHECK_MEM(&e1[72], "\x00\x00\x00\xfc\x00OpenBoot DP\x0a ", 18);
    /* descriptors 3 and 4 are dummies; the extension count is 0 */
    CHECK_EQ(e1[93], 0x10);
    CHECK_EQ(e1[111], 0x10);
    CHECK_EQ(e1[126], 0);
    /* refusals */
    CHECK(!agx_xdisp_edid(e1, 0, 1920, 1080, 60));
    CHECK(!agx_xdisp_edid(e1, 5, 1920, 1080, 60));
    CHECK(!agx_xdisp_edid(e1, 1, 1920, 1080, 144));
    CHECK(!agx_xdisp_edid(NULL, 1, 1920, 1080, 60));
}

TEST(xdisp_edid_of_a_4096_wide_mode_has_no_dtd_it_cannot_encode_and_still_checksums)
{
    uint8_t e[128];
    uint32_t i, sum = 0;
    struct agx_disp_timing t;

    CHECK(agx_xdisp_edid(e, 1, 4096, 2048, 60));
    for (i = 0; i < 128; i++)
        sum += e[i];
    CHECK_EQ(sum & 0xff, 0);
    CHECK_EQ(e[57], 0x10);   /* descriptor 1 is a dummy: 4096 wide does not fit a DTD */
    CHECK_EQ(e[24] & 2, 0);  /* so there is no preferred DTD */
    CHECK_MEM(&e[72], "\x00\x00\x00\xfc\x00OpenBoot DP\x0a ", 18);
    /* the signal for the mode lists carries it: totals and pixel rate without the 4095 limit */
    CHECK(agx_xdisp_timing(&t, 4096, 2048, 60));
    CHECK_EQ(t.htotal, 4096 + 160);
    CHECK_EQ(t.vtotal, 2048 + 141);
    CHECK_EQ(t.pixel_hz, (uint64_t)(4096 + 160) * (2048 + 141) * 60);
    CHECK(!agx_xdisp_timing(&t, 4096, 2048, 144));
}

TEST(xdisp_slot_plan_primaries_0_to_6_home_7)
{
    uint32_t stride = 0, i;
    uint64_t bytes = 0;

    for (i = 0; i < 7; i++)
        CHECK_EQ(agx_xdisp_slot_kind(i), AGX_XDISP_SLOT_PRIMARY);
    CHECK_EQ(agx_xdisp_slot_kind(7), AGX_XDISP_SLOT_HOME);
    CHECK_EQ(agx_xdisp_slot_kind(8), AGX_XDISP_SLOT_NONE);
    CHECK_EQ(agx_xdisp_slot_kind(0xff), AGX_XDISP_SLOT_NONE);
    CHECK_EQ(AGX_DFLIP_HOME_SLOT, 7);
    CHECK(agx_xdisp_home_geometry(1920, 1080, &stride, &bytes));
    CHECK_EQ(stride, 7680);
    CHECK_EQ(bytes, 507ull * 0x4000ull); /* 8,294,400 B = 506.25 pages, rounded up to 507 */
    CHECK(!agx_xdisp_home_geometry(0, 1080, &stride, &bytes));
    CHECK(!agx_xdisp_home_geometry(8192, 8192, &stride, &bytes)); /* above 32 MiB */
    CHECK(!agx_xdisp_home_geometry(1920, 1080, NULL, &bytes));
}

TEST(xdisp_vidpn_path_is_identity_only_and_display_0_is_not_ours)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = set1080(1);
    uint32_t s, t;

    agx_xdisp_init(&x);
    for (s = 1; s <= 4; s++)
        agx_xdisp_update(&x, s, &p, 1000, &a);
    for (s = 0; s <= 4; s++)
        for (t = 0; t <= 4; t++) {
            enum agx_xdisp_path r = agx_xdisp_path_check(&x, s, t);

            if (s == 0 && t == 0)
                CHECK_EQ(r, AGX_XDISP_PATH_NOT_OURS);
            else if (s == t)
                CHECK_EQ(r, AGX_XDISP_PATH_OK);
            else
                CHECK_EQ(r, AGX_XDISP_PATH_REFUSED);
        }
    CHECK_EQ(agx_xdisp_path_check(&x, 5, 5), AGX_XDISP_PATH_REFUSED);
    CHECK_EQ(agx_xdisp_path_check(&x, 1, 9), AGX_XDISP_PATH_REFUSED);
}

TEST(xdisp_display_0_is_untouched)
{
    struct agx_xdisp x, y;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = set1080(1);

    agx_xdisp_init(&x);
    agx_xdisp_init(&y);
    a.connect = 1;
    agx_xdisp_update(&x, 0, &p, 1000, &a);
    CHECK(!a.connect && !a.disconnect && !a.set_mode && !a.mode_changed && a.log == AGX_XDISP_LOG_NONE);
    p = linked(AGX_DFLIP_MM_IDLE);
    agx_xdisp_update(&x, 0, &p, 1000, &a);
    CHECK(!a.set_mode);
    agx_xdisp_update(&x, 5, &p, 1000, &a);
    CHECK(!a.set_mode);
    agx_xdisp_set_mode_result(&x, 0, 0, 1, 1000, &a);
    CHECK(!a.set_mode && a.log == AGX_XDISP_LOG_NONE);
    CHECK_MEM(&x, &y, sizeof x); /* no child changed */
    CHECK(agx_xdisp_child(&x, 0) == NULL);
    CHECK(agx_xdisp_child(&x, 5) == NULL);
    CHECK(!agx_xdisp_is_ext(0));
    CHECK(agx_xdisp_is_ext(1));
    CHECK(agx_xdisp_is_ext(4));
    CHECK(!agx_xdisp_is_ext(5));
    CHECK(!agx_xdisp_edid((uint8_t[128]){0}, 0, 1920, 1080, 60));
}

/* DisplayExt defaults to 1: with no dock every external display answers ABSENT / ATTACHED (no link): the four children stay disconnected whatever the number of
 * PROBEs, no SET_MODE is asked, nothing is logged, and display 0 (the internal panel) is not changed by any of it */
TEST(xdisp_no_dock_children_stay_disconnected_and_ask_nothing)
{
    struct agx_xdisp x, y;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe absent = pr(AGX_DFLIP_XS_ABSENT, 0, 0, 0, AGX_DFLIP_MM_IDLE, 0);
    struct agx_dflip_xprobe attached = pr(AGX_DFLIP_XS_ATTACHED, 0, 0, 0, AGX_DFLIP_MM_IDLE, 0);
    uint32_t d, i;

    agx_xdisp_init(&x);
    agx_xdisp_init(&y);
    for (i = 0; i < 50; i++)
        for (d = 0; d <= 4; d++) {
            agx_xdisp_update(&x, d, i & 1 ? &attached : &absent, 1000u + i, &a);
            CHECK(!a.connect && !a.disconnect && !a.set_mode && !a.mode_changed);
            CHECK_EQ(a.log, AGX_XDISP_LOG_NONE);
        }
    for (d = 1; d <= 4; d++) {
        CHECK(!agx_xdisp_child(&x, d)->connected);
        CHECK(!agx_xdisp_child(&x, d)->linked);
        CHECK_EQ(agx_xdisp_child(&x, d)->n_connect, 0);
        CHECK_EQ(agx_xdisp_child(&x, d)->n_set, 0);
    }
    CHECK(agx_xdisp_child(&x, 0) == NULL); /* the internal panel has no child of ours */
    /* a refused PROBE (the image has no pipe for the display) is also no event while nothing was connected */
    agx_xdisp_update(&x, 1, NULL, 9000, &a);
    CHECK(!a.disconnect && !a.connect && !a.set_mode);
    CHECK(!agx_xdisp_child(&x, 1)->connected);
    (void)y;
}

TEST(xdisp_log_line_is_cut_at_the_buffer)
{
    struct agx_xdisp_act a;
    char l[16];

    memset(&a, 0, sizeof a);
    a.d = 2;
    a.log = AGX_XDISP_LOG_CONNECT;
    a.log_w = 1920;
    a.log_h = 1080;
    a.log_hz = 60;
    CHECK_EQ(agx_xdisp_log_line(&a, l, sizeof l), 15);
    CHECK_STR(l, "xdisp: d=2 conn");
    a.log = AGX_XDISP_LOG_NONE;
    CHECK_EQ(agx_xdisp_log_line(&a, l, sizeof l), 0);
    CHECK_EQ(agx_xdisp_log_line(&a, NULL, 0), 0);
}

/* ---- the EDID Windows sees, from the real one (synthetic bytes only: no monitor data) ---- */

static void re_sum(uint8_t *b)
{
    uint32_t i, s = 0;

    for (i = 0; i < 127; i++)
        s += b[i];
    b[127] = (uint8_t)(0u - s);
}

/* a DisplayID extension block with the data blocks given as {tag, len} (payload bytes filled with 0x5a) */
static void re_did(uint8_t *b, const uint8_t (*db)[2], uint32_t n)
{
    uint32_t i, p = 5, s = 0;

    memset(b, 0, 128);
    b[0] = 0x70;
    b[1] = 0x12;
    for (i = 0; i < n; i++) {
        b[p] = db[i][0];
        b[p + 1] = 1;
        b[p + 2] = db[i][1];
        memset(b + p + 3, 0x5a, db[i][1]);
        p += 3u + db[i][1];
    }
    b[2] = (uint8_t)(p - 5);
    for (i = 1; i < p; i++)
        s += b[i];
    b[p] = (uint8_t)(0u - s);
    re_sum(b);
}

/* 6 blocks: base, CTA, DisplayID with the tile topology (+ a vendor block), three DisplayID Type I blocks */
static uint32_t re_make(uint8_t *e)
{
    static const uint8_t tile[2][2] = {{0x12, 22}, {0x7e, 10}}, t1[1][2] = {{0x03, 40}};
    uint32_t i;

    memset(e, 0, 768);
    memcpy(e, "\x00\xff\xff\xff\xff\xff\xff\x00", 8);
    e[8] = 0x06;
    e[9] = 0x10;
    e[10] = 0x42;
    e[11] = 0xae;
    e[12] = 0x11;
    e[13] = 0x22;
    e[14] = 0x33;
    e[15] = 0x44; /* the unit's serial */
    e[16] = 9;
    e[17] = 0x1f; /* its week and year */
    e[18] = 1;
    e[19] = 4;
    e[20] = 0xc5; /* digital, 12 bpc */
    e[21] = 60;
    e[22] = 33; /* size in cm */
    e[24] = 0x0a;
    for (i = 0; i < 10; i++)
        e[25 + i] = (uint8_t)(0x20 + i); /* chromaticity */
    e[54] = 0x11;
    e[55] = 0x22;
    e[56] = 0x80; /* a DTD (any bytes) */
    e[72 + 3] = 0xff;
    memcpy(e + 72 + 5, "SER1234567890", 13); /* monitor serial descriptor */
    e[90 + 3] = 0xfc;
    memcpy(e + 90 + 5, "Test Mon\n", 9);
    memset(e + 99, 0x20, 4);
    e[126] = 5;
    re_sum(e);
    memset(e + 128, 0, 128);
    e[128] = 0x02;
    e[129] = 3;
    e[130] = 4;
    e[131] = 0x40;
    e[132] = 0x7f; /* a CTA block with a bit of data */
    re_sum(e + 128);
    re_did(e + 256, tile, 2);
    for (i = 0; i < 3; i++)
        re_did(e + 384 + 128 * i, t1, 1);
    return 768;
}

TEST(xdisp_edid_real_drops_the_tile_block_replaces_the_serial_and_keeps_the_rest)
{
    uint8_t in[768], out[AGX_XDISP_EDID_MAX], keep[768];
    uint32_t n = 0, len = re_make(in), k, i;

    memcpy(keep, in, sizeof in);
    CHECK(agx_xdisp_edid_from_real(in, len, 2, out, &n));
    CHECK_MEM(in, keep, sizeof in); /* the input is not touched */
    CHECK_EQ(n, 640); /* 5 blocks: the tile block is gone */
    CHECK_EQ(out[126], 4);
    for (k = 0; k < n / 128; k++) {
        uint32_t s = 0;

        for (i = 0; i < 128; i++)
            s += out[128 * k + i];
        CHECK_EQ(s & 0xff, 0);
    }
    /* serial = the display number, fixed date, size / depth / chromaticity / name kept */
    CHECK_EQ(out[12], 2);
    CHECK_EQ(out[13] | out[14] | out[15], 0);
    CHECK_EQ(out[16], 0);
    CHECK_EQ(out[17], 0x24);
    CHECK_MEM(out + 8, in + 8, 4);
    CHECK_EQ(out[20], 0xc5);
    CHECK_EQ(out[21], 60);
    CHECK_EQ(out[22], 33);
    CHECK_MEM(out + 25, in + 25, 10);
    CHECK_MEM(out + 54, in + 54, 18);
    CHECK_MEM(out + 90, in + 90, 18);
    CHECK_MEM(out + 72, "\x00\x00\x00\xff\x00OB2\n   ", 12); /* the serial descriptor text replaced */
    CHECK(memcmp(out + 77, "SER1", 4) != 0);
    /* the CTA block and the three timing blocks are byte for byte */
    CHECK_MEM(out + 128, in + 128, 128);
    CHECK_MEM(out + 256, in + 384, 3 * 128);
    for (k = 1; k < n / 128; k++)
        CHECK(out[128 * k] != 0x70 || out[128 * k + 5] != 0x12); /* no tile data block tag in any DisplayID block */
}

TEST(xdisp_edid_real_without_a_tile_block_keeps_every_block_and_the_tile_only_block_goes)
{
    uint8_t in[768], out[AGX_XDISP_EDID_MAX];
    static const uint8_t two[2][2] = {{0x03, 20}, {0x12, 22}};
    uint32_t n = 0, len = re_make(in);

    /* the block with the tile topology after a timing data block: still dropped whole (timings in it go with it) */
    re_did(in + 256, two, 2);
    CHECK(agx_xdisp_edid_from_real(in, len, 4, out, &n));
    CHECK_EQ(n, 640);
    CHECK_EQ(out[12], 4);
    /* no tile block at all: nothing is dropped, ext count unchanged */
    {
        static const uint8_t ok[1][2] = {{0x03, 20}};

        re_did(in + 256, ok, 1);
        CHECK(agx_xdisp_edid_from_real(in, len, 1, out, &n));
        CHECK_EQ(n, 768);
        CHECK_EQ(out[126], 5);
        CHECK_MEM(out + 128, in + 128, 5 * 128);
    }
    /* base block alone */
    in[126] = 0;
    re_sum(in);
    CHECK(agx_xdisp_edid_from_real(in, 128, 3, out, &n));
    CHECK_EQ(n, 128);
    CHECK_EQ(out[126], 0);
}

TEST(xdisp_edid_real_rejects_the_malformed)
{
    uint8_t in[768], out[AGX_XDISP_EDID_MAX], t[768 + 128];
    uint32_t n = 77, len = re_make(in);

    CHECK(!agx_xdisp_edid_from_real(NULL, len, 1, out, &n));
    CHECK(!agx_xdisp_edid_from_real(in, len, 1, NULL, &n));
    CHECK(!agx_xdisp_edid_from_real(in, len, 1, out, NULL));
    CHECK(!agx_xdisp_edid_from_real(in, len, 0, out, &n)); /* display outside 1..4 */
    CHECK(!agx_xdisp_edid_from_real(in, len, 5, out, &n));
    CHECK(!agx_xdisp_edid_from_real(in, 0, 1, out, &n));
    CHECK(!agx_xdisp_edid_from_real(in, 127, 1, out, &n));
    CHECK(!agx_xdisp_edid_from_real(in, 700, 1, out, &n)); /* not a multiple of 128 */
    CHECK(!agx_xdisp_edid_from_real(in, 640, 1, out, &n)); /* byte 126 says 6 blocks */
    memset(t, 0, sizeof t);
    memcpy(t, in, 768);
    t[126] = 8;
    re_sum(t);
    CHECK(!agx_xdisp_edid_from_real(t, 1152, 1, out, &n)); /* above 1024 */
    memcpy(t, in, 768);
    t[0] = 0x01; /* bad header */
    CHECK(!agx_xdisp_edid_from_real(t, 768, 1, out, &n));
    memcpy(t, in, 768);
    t[300] ^= 0x10; /* a block sum is off */
    CHECK(!agx_xdisp_edid_from_real(t, 768, 1, out, &n));
    memcpy(t, in, 768);
    t[20] ^= 1; /* the base sum is off */
    CHECK(!agx_xdisp_edid_from_real(t, 768, 1, out, &n));
    /* a DisplayID block whose own checksum is wrong (the block sum fixed up) */
    memcpy(t, in, 768);
    t[256 + 20] ^= 1;
    re_sum(t + 256);
    CHECK(!agx_xdisp_edid_from_real(t, 768, 1, out, &n));
    /* a data block that runs past the section */
    memcpy(t, in, 768);
    t[256 + 7] = 120;
    {
        uint32_t i, s = 0;

        for (i = 1; i <= 5u + t[256 + 2]; i++)
            s += t[256 + i];
        t[256 + 5 + t[256 + 2]] = (uint8_t)(t[256 + 5 + t[256 + 2]] - s);
        re_sum(t + 256);
    }
    CHECK(!agx_xdisp_edid_from_real(t, 768, 1, out, &n));
    CHECK_EQ(n, 77); /* never written on a rejection */
}

/* a fake EL2 that serves the EDID_CHUNK op from a kept EDID */
struct re_el2 {
    const uint8_t *edid;
    uint32_t len;
    uint32_t calls, last_d;
    int flip_total_at; /* the chunk at which the stated length changes (-1: never) */
};

static int64_t re_call(void *ctx, uint32_t op, uint32_t d, const uint64_t a[5], uint64_t r[6])
{
    struct re_el2 *e = ctx;
    uint32_t i, n, off;

    memset(r, 0, 6 * sizeof r[0]);
    e->calls++;
    e->last_d = d;
    if (op != AGX_DFLIP_OP_EDID_CHUNK)
        return AGX_DFLIP_E_INVALID;
    if (!e->edid)
        return 0;
    if (a[0] >= (e->len + 39u) / 40u)
        return AGX_DFLIP_E_INVALID;
    off = (uint32_t)a[0] * 40u;
    n = e->len - off < 40u ? e->len - off : 40u;
    r[0] = 1ull | ((uint64_t)(e->flip_total_at == (int)a[0] ? e->len - 128u : e->len) << 16);
    for (i = 0; i < n; i++)
        r[1 + i / 8] |= (uint64_t)e->edid[off + i] << (8 * (i % 8));
    return 0;
}

TEST(xdisp_edid_fetch_reassembles_the_chunks_and_refuses_none_and_odd_answers)
{
    uint8_t in[768], got[AGX_XDISP_EDID_MAX];
    struct re_el2 e = {in, 768, 0, 0, -1};
    uint32_t len = 0;

    re_make(in);
    memset(got, 0, sizeof got);
    CHECK(agx_xdisp_edid_fetch(re_call, &e, 3, got, &len));
    CHECK_EQ(len, 768);
    CHECK_EQ(e.calls, 20); /* 768 / 40 = 19.2 -> 20 chunks */
    CHECK_EQ(e.last_d, 3);
    CHECK_MEM(got, in, 768);
    /* none: the EL2 has no EDID (or an image without the switch): one call, no result */
    e.edid = NULL;
    e.calls = 0;
    CHECK(!agx_xdisp_edid_fetch(re_call, &e, 1, got, &len));
    CHECK_EQ(e.calls, 1);
    /* the stated length changes between chunks */
    e.edid = in;
    e.flip_total_at = 5;
    CHECK(!agx_xdisp_edid_fetch(re_call, &e, 1, got, &len));
    /* a length that is not 128 * n */
    e.flip_total_at = -1;
    e.len = 700;
    CHECK(!agx_xdisp_edid_fetch(re_call, &e, 1, got, &len));
    /* bad display */
    e.len = 768;
    CHECK(!agx_xdisp_edid_fetch(re_call, &e, 0, got, &len));
    CHECK(!agx_xdisp_edid_fetch(NULL, &e, 1, got, &len));
    /* fetch then build: the whole path of the guest */
    {
        uint8_t out[AGX_XDISP_EDID_MAX];
        uint32_t n = 0;

        CHECK(agx_xdisp_edid_fetch(re_call, &e, 2, got, &len));
        CHECK(agx_xdisp_edid_from_real(got, len, 2, out, &n));
        CHECK_EQ(n, 640);
    }
}

TEST(xdisp_edid_chunk_args_and_decode)
{
    uint64_t a[5], r[6] = {0};
    uint8_t b[1024];
    uint32_t total = 99;

    agx_dflip_edid_chunk_args(7, a);
    CHECK_EQ(a[0], 7);
    CHECK_EQ(a[1] | a[2] | a[3] | a[4], 0);
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 0, b, sizeof b, &total), AGX_OK); /* none */
    CHECK_EQ(total, 0);
    CHECK_EQ(agx_dflip_edid_chunk_decode(AGX_DFLIP_E_INVALID, r, 0, b, sizeof b, &total), AGX_EINVAL);
    r[0] = 1ull | (256ull << 16);
    r[1] = 0x0807060504030201ull;
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 0, b, sizeof b, &total), AGX_OK);
    CHECK_EQ(total, 256);
    CHECK_EQ(b[0], 1);
    CHECK_EQ(b[7], 8);
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 6, b, sizeof b, &total), AGX_OK); /* last chunk: 16 bytes */
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 7, b, sizeof b, &total), AGX_EINVAL); /* past the end */
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 6, b, 250, &total), AGX_EINVAL); /* does not fit the buffer */
    r[0] = 2ull | (256ull << 16);
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 0, b, sizeof b, &total), AGX_EINVAL);
    r[0] = 1ull | (2048ull << 16);
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 0, b, sizeof b, &total), AGX_EINVAL);
    r[0] = 1ull | (130ull << 16);
    CHECK_EQ(agx_dflip_edid_chunk_decode(0, r, 0, b, sizeof b, &total), AGX_EINVAL);
}

/* ---- MODE120: the refresh rates offered to the VidPN come from the DCP's list ---- */
struct ml_ent {
    uint32_t w, h, valid;
    double hz;
};
struct ml_el2 {
    uint32_t n;
    const struct ml_ent *e;
    int fail_at;                  /* the call at this index is refused (-1 none) */
    uint32_t calls;
};

static int64_t ml_call(void *ctx, uint32_t op, uint32_t d, const uint64_t a[5], uint64_t r[6])
{
    struct ml_el2 *m = ctx;
    uint32_t i = (uint32_t)a[0];

    (void)d;
    memset(r, 0, 6 * sizeof r[0]);
    m->calls++;
    if (op != AGX_DFLIP_OP_MODES || (m->fail_at >= 0 && (uint32_t)m->fail_at == i))
        return AGX_DFLIP_E_INVALID;
    if (i >= m->n)
        return AGX_DFLIP_E_INVALID;
    r[0] = (uint64_t)m->e[i].w | ((uint64_t)m->e[i].h << 32);
    r[1] = (uint64_t)(uint32_t)(m->e[i].hz * 65536.0) | ((uint64_t)m->e[i].valid << 32);
    r[3] = m->n;
    return 0;
}

/* the XDR's list as logged (indices 16, 24, 26, then 59.940 / 50 / 47.999 / 47.952 / 120.000), with other sizes and an invalid entry mixed in */
static const struct ml_ent XDR_LIST[] = {
    {3840, 2160, 1, 60.0},   {5120, 2880, 1, 60.000},   {5120, 2880, 1, 59.999}, {5120, 2880, 1, 120.041}, {5120, 2880, 1, 59.940},
    {5120, 2880, 1, 50.0},   {5120, 2880, 1, 47.999},   {5120, 2880, 1, 47.952}, {5120, 2880, 1, 120.000}, {2560, 1440, 1, 120.0},
    {5120, 2880, 0, 100.0},  {5120, 2880, 1, 144.0},    {5120, 2880, 1, 10.0},
};

TEST(xdisp_hz_fetch_offers_the_sinks_rates_for_the_size_and_nothing_else)
{
    struct ml_el2 m = {sizeof XDR_LIST / sizeof XDR_LIST[0], XDR_LIST, -1, 0};
    struct agx_xdisp_hzlist l;

    CHECK(agx_xdisp_hz_fetch(ml_call, &m, 1, 5120, 2880, 60, &l));
    CHECK_EQ(m.calls, 13);
    CHECK_EQ(l.n, 2);                       /* 120 and 60: 120.041 and 120.000 are one, 60.000 / 59.999 / 59.940 are one; 50 and 48 are not paced by the flip service */
    CHECK_EQ(l.hz[0], 120);
    CHECK_EQ(l.hz[1], 60);
    CHECK(agx_xdisp_hz_listed(&l, 120) && agx_xdisp_hz_listed(&l, 60) && !agx_xdisp_hz_listed(&l, 100) && !agx_xdisp_hz_listed(&l, 144) && !agx_xdisp_hz_listed(&l, 10));
    /* another size: its own rates (and the other size's entries are not offered) */
    CHECK(agx_xdisp_hz_fetch(ml_call, &m, 2, 2560, 1440, 120, &l));
    CHECK_EQ(l.n, 1);
    CHECK_EQ(l.hz[0], 120);
    /* the SET rate is always in the list, even when the sink's list has no such entry */
    CHECK(agx_xdisp_hz_fetch(ml_call, &m, 1, 3840, 2160, 30, &l));
    CHECK_EQ(l.n, 2);
    CHECK_EQ(l.hz[0], 60);
    CHECK_EQ(l.hz[1], 30);
}

TEST(xdisp_hz_fetch_falls_back_to_the_set_rate_when_el2_has_no_list)
{
    struct ml_el2 m = {sizeof XDR_LIST / sizeof XDR_LIST[0], XDR_LIST, 0, 0};
    struct agx_xdisp_hzlist l;

    /* MODES refused on the first call (an old EL2, or the list not read yet): the one rate, the behaviour before */
    CHECK(agx_xdisp_hz_fetch(ml_call, &m, 1, 5120, 2880, 60, &l));
    CHECK_EQ(m.calls, 1);
    CHECK_EQ(l.n, 1);
    CHECK_EQ(l.hz[0], 60);
    /* refused in the middle: what was read stays, nothing is invented */
    m.fail_at = 4;
    m.calls = 0;
    CHECK(agx_xdisp_hz_fetch(ml_call, &m, 1, 5120, 2880, 60, &l));
    CHECK_EQ(l.n, 2);
    CHECK_EQ(l.hz[0], 120);
    CHECK_EQ(l.hz[1], 60);
    /* no call function, a SET mode that is not offered, a display outside 1..4 */
    CHECK(agx_xdisp_hz_fetch(NULL, NULL, 1, 5120, 2880, 60, &l));
    CHECK_EQ(l.n, 1);
    CHECK(!agx_xdisp_hz_fetch(ml_call, &m, 1, 5120, 2880, 200, &l));
    CHECK_EQ(l.n, 0);
    CHECK(!agx_xdisp_hz_fetch(ml_call, &m, 0, 5120, 2880, 60, &l));
    CHECK(!agx_xdisp_hz_fetch(ml_call, &m, 5, 5120, 2880, 60, &l));
    CHECK(!agx_xdisp_hz_fetch(ml_call, &m, 1, 5120, 2880, 60, NULL));
}

TEST(xdisp_hz_of_ratio_rounds_to_the_nearest_hz)
{
    CHECK_EQ(agx_xdisp_hz_of_ratio(120, 1), 120);
    CHECK_EQ(agx_xdisp_hz_of_ratio(120041, 1000), 120);
    CHECK_EQ(agx_xdisp_hz_of_ratio(59940, 1000), 60);
    CHECK_EQ(agx_xdisp_hz_of_ratio(60, 0), 0);
    CHECK_EQ(agx_xdisp_hz_of_ratio(70000, 1), 0);
}

TEST(xdisp_hz_request_asks_for_the_set_size_at_another_offered_rate_only)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = pr(AGX_DFLIP_XS_MODESET, 5120, 2880, 60, AGX_DFLIP_MM_SET, 1);

    agx_xdisp_init(&x);
    CHECK(!agx_xdisp_hz_request(&x, 1, 120, &a)); /* not connected */
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    CHECK(agx_xdisp_child(&x, 1)->connected && agx_xdisp_child(&x, 1)->mode_offered && agx_xdisp_child(&x, 1)->hz == 60);
    CHECK(agx_xdisp_hz_request(&x, 1, 120, &a));
    CHECK(a.set_mode && a.d == 1 && a.set_w == 5120 && a.set_h == 2880 && a.set_hz == 120);
    CHECK(!agx_xdisp_hz_request(&x, 1, 60, &a));   /* the SET rate: nothing to ask */
    CHECK(!a.set_mode);
    CHECK(!agx_xdisp_hz_request(&x, 1, 144, &a));  /* a rate the driver does not carry */
    CHECK(!agx_xdisp_hz_request(&x, 1, 0, &a));
    CHECK(!agx_xdisp_hz_request(&x, 0, 120, &a));
    CHECK(!agx_xdisp_hz_request(&x, 5, 120, &a));
    CHECK(!agx_xdisp_hz_request(&x, 1, 120, NULL));
    /* the request changes no state: the child still shows the SET mode until a PROBE shows another */
    CHECK_EQ(agx_xdisp_child(&x, 1)->hz, 60);
    p = pr(AGX_DFLIP_XS_MODESET, 5120, 2880, 120, AGX_DFLIP_MM_SET, 2);
    agx_xdisp_update(&x, 1, &p, 2000, &a);
    CHECK(a.mode_changed);
    CHECK_EQ(agx_xdisp_child(&x, 1)->hz, 120);
    CHECK(agx_xdisp_child(&x, 1)->mode_offered);
}

TEST(xdisp_default_request_stays_native_at_60)
{
    struct agx_xdisp x;
    struct agx_xdisp_act a;
    struct agx_dflip_xprobe p = pr(AGX_DFLIP_XS_LINKED, 0, 0, 0, AGX_DFLIP_MM_IDLE, 0);

    agx_xdisp_init(&x);
    agx_xdisp_update(&x, 1, &p, 1000, &a);
    CHECK(a.set_mode);
    CHECK_EQ(a.set_w | a.set_h, 0);
    CHECK_EQ(a.set_hz, 60); /* the boot default: the cap of the native request is not the 120 of the offered modes */
}
