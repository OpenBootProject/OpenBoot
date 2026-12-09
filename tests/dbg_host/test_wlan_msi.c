// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* wlan_msi.c: the GICv2m frame the guest sees for the passed Bluetooth function, the route from its MSI programming, the AIC event match. */
#include "dbg_test.h"
#include "wlan_msi.h"

static const struct wlan_msi_frame fr = {0x1F001500000ULL, 160, 32};

TEST(msi_frame_typer)
{
    CHECK_EQ(wlan_msi_frame_read(&fr, WLAN_MSI_TYPER), 0x00a00020u);
    CHECK_EQ(wlan_msi_frame_read(&fr, WLAN_MSI_IIDR), 0);
    CHECK_EQ(wlan_msi_frame_read(&fr, WLAN_MSI_SETSPI), 0);
    CHECK_EQ(wlan_msi_frame_read(&fr, 0xffc), 0);
}

/* the firmware hand-over's report of the MADT frame (x3): only the frame EL2 serves passes; no tag = an older firmware, not compared */
TEST(msi_frame_report)
{
    static const struct wlan_msi_frame tb = {0x1F001500000ULL, 160, 96};
    u32 b = 1, c = 1;

    CHECK_EQ(wlan_msi_frame_report(&fr, WLAN_MSI_FRAME_TAG | 160u << 16 | 32u, &b, &c), WLAN_MSI_REP_OK);
    CHECK_EQ(b, 160);
    CHECK_EQ(c, 32);
    CHECK_EQ(wlan_msi_frame_report(&tb, WLAN_MSI_FRAME_TAG | 160u << 16 | 96u, &b, &c), WLAN_MSI_REP_OK);
    /* a 96-SPI MADT over a 32-SPI EL2 frame (Windows would hand out 192..255, which nothing raises), and the reverse */
    CHECK_EQ(wlan_msi_frame_report(&fr, WLAN_MSI_FRAME_TAG | 160u << 16 | 96u, &b, &c), WLAN_MSI_REP_MISMATCH);
    CHECK_EQ(c, 96);
    CHECK_EQ(wlan_msi_frame_report(&tb, WLAN_MSI_FRAME_TAG | 160u << 16 | 32u, &b, &c), WLAN_MSI_REP_MISMATCH);
    CHECK_EQ(wlan_msi_frame_report(&fr, WLAN_MSI_FRAME_TAG | 161u << 16 | 32u, &b, &c), WLAN_MSI_REP_MISMATCH);
    CHECK_EQ(b, 161);
    /* the firmware published no frame (count 0) */
    CHECK_EQ(wlan_msi_frame_report(&fr, WLAN_MSI_FRAME_TAG | 160u << 16, &b, &c), WLAN_MSI_REP_MISMATCH);
    /* no tag: whatever the low bits say, nothing is compared */
    CHECK_EQ(wlan_msi_frame_report(&fr, 0, &b, &c), WLAN_MSI_REP_UNTAGGED);
    CHECK_EQ(b, 0);
    CHECK_EQ(c, 0);
    CHECK_EQ(wlan_msi_frame_report(&fr, 160u << 16 | 96u, &b, &c), WLAN_MSI_REP_UNTAGGED);
    CHECK_EQ(wlan_msi_frame_report(&fr, 0x4D53494700000000ull | 160u << 16 | 32u, &b, &c), WLAN_MSI_REP_UNTAGGED);
}

TEST(msi_frame_setspi)
{
    CHECK_EQ(wlan_msi_frame_write(&fr, WLAN_MSI_SETSPI, 160), 160);
    CHECK_EQ(wlan_msi_frame_write(&fr, WLAN_MSI_SETSPI, 191), 191);
    CHECK_EQ(wlan_msi_frame_write(&fr, WLAN_MSI_SETSPI, 192), 0);
    CHECK_EQ(wlan_msi_frame_write(&fr, WLAN_MSI_SETSPI, 159), 0);
    CHECK_EQ(wlan_msi_frame_write(&fr, WLAN_MSI_TYPER, 160), 0);
}

TEST(msi_route)
{
    CHECK_EQ(wlan_msi_route(&fr, true, 0x1F001500040ULL, 160), 160);
    CHECK_EQ(wlan_msi_route(&fr, true, 0x1F001500040ULL, 175), 175);
    CHECK_EQ(wlan_msi_route(&fr, false, 0x1F001500040ULL, 160), 0);
    CHECK_EQ(wlan_msi_route(&fr, true, 0x1F001500000ULL, 160), 0);
    CHECK_EQ(wlan_msi_route(&fr, true, 0xfffff000ULL, 0), 0);
    CHECK_EQ(wlan_msi_route(&fr, true, 0x1F001500040ULL, 192), 0);
    CHECK_EQ(wlan_msi_route(&fr, true, 0x1F001500040ULL, 0), 0);
}

TEST(msi_event_match)
{
    CHECK(wlan_msi_event_is(0x00010720u, 0x720, 3104));
    CHECK(!wlan_msi_event_is(0x00010721u, 0x720, 3104));
    CHECK(!wlan_msi_event_is(0x00040720u, 0x720, 3104)); /* an IPI-type event */
    CHECK(!wlan_msi_event_is(0x01010720u, 0x720, 3104)); /* die 1 */
    CHECK(wlan_msi_event_is(0x01010720u, 3104 + 0x720, 3104));
    CHECK(!wlan_msi_event_is(0, 0x720, 3104));
    CHECK(!wlan_msi_event_is(0x00010720u, 0x720, 0));
}

TEST(msi_fn_block)
{
    struct wlan_msi_fn bt = {0, 1, 160, 1}, wifi = {16, 16, 176, 16}, one = {16, 16, 161, 1};

    CHECK(wlan_msi_fn_ok(&bt, 32));
    CHECK(wlan_msi_fn_ok(&wifi, 32));
    CHECK(!wlan_msi_fn_ok(&wifi, 24));                              /* the block leaves the port's pool */
    CHECK(!wlan_msi_fn_ok(&(struct wlan_msi_fn){8, 16, 176, 16}, 32)); /* MSI replaces the low data bits: the base is a multiple of the count */
    CHECK(!wlan_msi_fn_ok(&(struct wlan_msi_fn){0, 3, 160, 1}, 32));
    CHECK(!wlan_msi_fn_ok(&(struct wlan_msi_fn){0, 4, 160, 8}, 32)); /* the guest cannot enable more than the device has */
    CHECK_EQ(wlan_msi_map_entry(0), 0x80000000u);
    CHECK_EQ(wlan_msi_map_entry(31), 0x8000001fu);
    CHECK_EQ(wlan_msi_fn_spi(&fr, &bt, 0), 160);
    CHECK_EQ(wlan_msi_fn_spi(&fr, &bt, 1), 0);
    CHECK_EQ(wlan_msi_fn_spi(&fr, &wifi, 0), 176);
    CHECK_EQ(wlan_msi_fn_spi(&fr, &wifi, 8), 184); /* data-rx */
    CHECK_EQ(wlan_msi_fn_spi(&fr, &wifi, 15), 191);
    CHECK_EQ(wlan_msi_fn_spi(&fr, &wifi, 16), 0);
    CHECK_EQ(wlan_msi_fn_spi(&fr, &one, 0), 161); /* a guest with one message gets every device message on it */
    CHECK_EQ(wlan_msi_fn_spi(&fr, &one, 8), 161);
    CHECK_EQ(wlan_msi_fn_spi(&fr, &(struct wlan_msi_fn){16, 16, 0, 1}, 3), 0);    /* route off */
}

TEST(msi_event_pool)
{
    CHECK_EQ(wlan_msi_event_pool(0x00010720u, 0x720, 32, 3104), 0);
    CHECK_EQ(wlan_msi_event_pool(0x00010738u, 0x720, 32, 3104), 24);
    CHECK_EQ(wlan_msi_event_pool(0x0001073fu, 0x720, 32, 3104), 31);
    CHECK_EQ(wlan_msi_event_pool(0x00010740u, 0x720, 32, 3104), -1);
    CHECK_EQ(wlan_msi_event_pool(0x0001071fu, 0x720, 32, 3104), -1);
    CHECK_EQ(wlan_msi_event_pool(0x00040720u, 0x720, 32, 3104), -1); /* an IPI */
    CHECK_EQ(wlan_msi_event_pool(0x01010720u, 0x720, 32, 3104), -1); /* die 1 */
    CHECK_EQ(wlan_msi_event_pool(0x000105f3u, 0x720, 32, 3104), -1); /* the port's own interrupt */
}

TEST(msi_route_n)
{
    CHECK_EQ(wlan_msi_route_n(&fr, true, 0x1F001500040ULL, 176, 4), 176);
    CHECK_EQ(wlan_msi_route_n(&fr, true, 0x1F001500040ULL, 160, 5), 160);
    CHECK_EQ(wlan_msi_route_n(&fr, true, 0x1F001500040ULL, 161, 0), 161);
    CHECK_EQ(wlan_msi_route_n(&fr, true, 0x1F001500040ULL, 184, 4), 0); /* not a multiple of 16 */
    CHECK_EQ(wlan_msi_route_n(&fr, true, 0x1F001500040ULL, 176, 5), 0); /* 32 messages from 176 leave the frame */
    CHECK_EQ(wlan_msi_route_n(&fr, false, 0x1F001500040ULL, 176, 4), 0);
    CHECK_EQ(wlan_msi_route_n(&fr, true, 0x1F001500000ULL, 176, 4), 0);
    CHECK_EQ(wlan_msi_route_n(&fr, true, 0x1F001500040ULL, 176, 6), 0);
}

TEST(msi_trial_proves_the_path_by_its_first_vector)
{
    struct wlan_msi_trial t;

    wlan_msi_trial_init(&t, true);
    CHECK_EQ(t.state, WLAN_MSI_T_CAUSE);
    CHECK(!wlan_msi_trial_valid(&t)); /* starts on the port-interrupt delivery */
    CHECK_EQ(wlan_msi_trial_tick(&t, 100000), WLAN_MSI_ACT_NONE);
    CHECK_EQ(wlan_msi_trial_cause(&t, 100100), WLAN_MSI_ACT_VALID); /* the device sends: try the vectors */
    CHECK(wlan_msi_trial_valid(&t));
    CHECK_EQ(wlan_msi_trial_cause(&t, 100200), WLAN_MSI_ACT_NONE); /* a message without a valid entry */
    CHECK_EQ(wlan_msi_trial_tick(&t, 100300), WLAN_MSI_ACT_NONE);
    CHECK_EQ(wlan_msi_trial_vector(&t, 100400), WLAN_MSI_ACT_NONE);
    CHECK_EQ(t.state, WLAN_MSI_T_OK);
    CHECK_EQ(wlan_msi_trial_tick(&t, 900000), WLAN_MSI_ACT_NONE); /* for good */
    CHECK_EQ(wlan_msi_trial_cause(&t, 900001), WLAN_MSI_ACT_NONE);
    CHECK(wlan_msi_trial_valid(&t));
}

TEST(msi_trial_falls_back_after_three_dead_trials)
{
    struct wlan_msi_trial t;
    u64 now = 1000;

    wlan_msi_trial_init(&t, true);
    for (u32 i = 0; i < WLAN_MSI_STRIKES; i++) {
        CHECK_EQ(wlan_msi_trial_cause(&t, now), WLAN_MSI_ACT_VALID);
        CHECK_EQ(wlan_msi_trial_tick(&t, now + WLAN_MSI_TRIAL_MS - 1), WLAN_MSI_ACT_NONE);
        CHECK_EQ(wlan_msi_trial_tick(&t, now + WLAN_MSI_TRIAL_MS), WLAN_MSI_ACT_CLEARED); /* nothing came by a vector */
        CHECK_EQ(t.state, WLAN_MSI_T_WATCH);
        now += WLAN_MSI_TRIAL_MS + 30; /* and 30 ms later the cause delivers again: the device was sending */
    }
    CHECK_EQ(wlan_msi_trial_cause(&t, now), WLAN_MSI_ACT_NONE);
    CHECK_EQ(t.state, WLAN_MSI_T_OFF);
    CHECK_EQ(t.strikes, WLAN_MSI_STRIKES);
    CHECK_EQ(t.trials, WLAN_MSI_STRIKES);
    CHECK(!wlan_msi_trial_valid(&t));
    CHECK_EQ(wlan_msi_trial_cause(&t, now + 10), WLAN_MSI_ACT_NONE);
    CHECK_EQ(wlan_msi_trial_vector(&t, now + 20), WLAN_MSI_ACT_NONE); /* stays off */
    CHECK_EQ(wlan_msi_trial_tick(&t, now + 99999), WLAN_MSI_ACT_NONE);
}

TEST(msi_trial_an_idle_device_is_no_strike)
{
    struct wlan_msi_trial t;

    wlan_msi_trial_init(&t, true);
    CHECK_EQ(wlan_msi_trial_cause(&t, 0), WLAN_MSI_ACT_VALID);
    CHECK_EQ(wlan_msi_trial_tick(&t, 5000), WLAN_MSI_ACT_CLEARED);
    CHECK_EQ(wlan_msi_trial_cause(&t, 5000 + WLAN_MSI_TRIAL_MS), WLAN_MSI_ACT_VALID); /* silent on the cause as well for a whole window */
    CHECK_EQ(t.strikes, 0);
    CHECK_EQ(t.trials, 2);
    CHECK_EQ(wlan_msi_trial_tick(&t, 15000), WLAN_MSI_ACT_CLEARED);
    CHECK_EQ(wlan_msi_trial_vector(&t, 15001), WLAN_MSI_ACT_VALID); /* a message that was under way: the path works, the entries go back */
    CHECK_EQ(t.state, WLAN_MSI_T_OK);
}

TEST(msi_trial_off_without_the_register_checks)
{
    struct wlan_msi_trial t;

    wlan_msi_trial_init(&t, false);
    CHECK_EQ(wlan_msi_trial_cause(&t, 1), WLAN_MSI_ACT_NONE);
    CHECK_EQ(wlan_msi_trial_tick(&t, 99999), WLAN_MSI_ACT_NONE);
    CHECK_EQ(wlan_msi_trial_vector(&t, 2), WLAN_MSI_ACT_NONE);
    CHECK(!wlan_msi_trial_valid(&t));
}
