// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* wlan_fnrst.h: the reset of the N1's Wi-Fi function in steps, against a fake function: a firmware that runs, one that has aborted, one that never stops, a function that does
 * not come back, a firmware that does not start; and that the steps never wait, never touch the function in its quiet time and end inside a bound. */
#include "dbg_test.h"

#include "wlan_fnrst.h"
#include <string.h>

#define CAP 0x70u
static struct {
    u32 f80, devctl, id;     /* what the configuration words read */
    bool stops, pending, returns, starts, crashes;
    u64 now, flr;            /* the reset's time, 0: not yet */
    u32 zeros, parts, order; /* words zeroed; slices restored; a digit per thing that happened */
    u32 quiet_accesses, per_call;
} f;

static void touch(void)
{
    f.per_call++;
    if (f.flr && f.now < f.flr + 100)
        f.quiet_accesses++;
}
static u32 rd(void *ctx, u32 reg)
{
    (void)ctx;
    touch();
    if (reg == 0xf80)
        return f.f80;
    if (reg == CAP + 8)
        return f.devctl | (f.pending ? 0x00200000u : 0);
    if (reg == 0)
        return f.flr && (!f.returns || f.now < f.flr + 130) ? 0xffffffffu : f.id;
    return 0;
}
static void wr(void *ctx, u32 reg, u32 val)
{
    (void)ctx;
    touch();
    if (reg == 0xf84 && val == 1) {
        f.order = f.order * 10 + 1;
        if (f.stops)
            f.f80 = 5;
    } else if (reg >= 0xf80 && val == 0)
        f.zeros++;
    else if (reg == CAP + 8) {
        CHECK_EQ(val >> 16, 0); /* no status bit is cleared */
        CHECK_EQ(val & 0x7fff, f.devctl & 0x7fff);
        CHECK(val & 0x8000);
        f.order = f.order * 10 + 2;
        f.flr = f.now;
    }
}
static bool restore(void *ctx, u32 part)
{
    (void)ctx;
    touch();
    CHECK_EQ(part, f.parts);
    if (!part)
        f.order = f.order * 10 + 3;
    return ++f.parts < 17;
}
static bool stage(void *ctx, u32 *exec, u32 *ipc)
{
    (void)ctx;
    touch();
    if (f.crashes) {
        *exec = 3;
        return true;
    }
    if (!f.starts)
        return false;
    *exec = f.now >= f.flr + 400 ? 2 : 0;
    *ipc = 0;
    return true;
}
static const struct wlan_fnrst_ops o = {rd, wr, restore, stage, NULL};

/* the tick: every 4 ms; returns the ms until the end */
static u64 go(struct wlan_fnrst *r)
{
    u64 t0 = f.now;

    wlan_fnrst_begin(r, CAP, f.now);
    CHECK(wlan_fnrst_busy(r));
    CHECK_EQ(wlan_fnrst_ctl(r, 3), 0x301);
    while (wlan_fnrst_busy(r) && f.now - t0 < 10000) {
        f.now += 4;
        f.per_call = 0;
        wlan_fnrst_step(r, &o, f.now);
        CHECK(f.per_call <= 33); /* the zeroing is the longest */
    }
    CHECK_EQ(f.quiet_accesses, 0);
    return f.now - t0;
}
static void fresh(void)
{
    memset(&f, 0, sizeof f);
    f.now = 1000000;
    f.id = WLAN_FNRST_ID;
    f.devctl = 0x2810;
    f.stops = f.returns = f.starts = true;
}

TEST(fnrst_running_firmware)
{
    struct wlan_fnrst r;

    fresh();
    CHECK(go(&r) < 700);
    CHECK_EQ(r.step, WLAN_FNRST_DONE);
    CHECK_EQ(f.order, 123);  /* asked to stop, reset, restored */
    CHECK_EQ(f.zeros, 32);
    CHECK_EQ(f.parts, 17);
    CHECK_EQ(wlan_fnrst_ctl(&r, 4), 0x402);
}

TEST(fnrst_aborted_firmware)
{
    struct wlan_fnrst r;

    fresh();
    f.f80 = 5; /* as the capture of an abort shows it: it is not asked again */
    (void)go(&r);
    CHECK_EQ(r.step, WLAN_FNRST_DONE);
    CHECK_EQ(f.order, 23);
}

TEST(fnrst_firmware_that_does_not_stop)
{
    struct wlan_fnrst r;

    fresh();
    f.stops = false;
    f.pending = true;
    CHECK(go(&r) < 1300);
    CHECK_EQ(r.step, WLAN_FNRST_DONE);
    CHECK_EQ(f.order, 123);
}

TEST(fnrst_function_gone)
{
    struct wlan_fnrst r;

    fresh();
    f.returns = false;
    CHECK(go(&r) < 800);
    CHECK_EQ(r.step, WLAN_FNRST_FAILED);
    CHECK_EQ(r.failed_at, WLAN_FNRST_BACK);
    CHECK_EQ(f.parts, 0); /* nothing is written to a function that is not there */
    CHECK_EQ(wlan_fnrst_ctl(&r, 1), 0x103);
}

TEST(fnrst_firmware_does_not_start)
{
    struct wlan_fnrst r;

    fresh();
    f.starts = false;
    CHECK(go(&r) < 4000);
    CHECK_EQ(r.step, WLAN_FNRST_FAILED);
    CHECK_EQ(r.failed_at, WLAN_FNRST_START);
    fresh();
    f.crashes = true;
    CHECK(go(&r) < 700);
    CHECK_EQ(r.step, WLAN_FNRST_FAILED);
    CHECK_EQ(r.exec, 3);
}

TEST(fnrst_states)
{
    struct wlan_fnrst r = {0};

    CHECK(!wlan_fnrst_busy(&r));
    CHECK_EQ(wlan_fnrst_ctl(&r, 0), 0);
    CHECK_EQ(wlan_fnrst_step(&r, &o, 5), WLAN_FNRST_IDLE);
    r.step = WLAN_FNRST_FAILED;
    CHECK(!wlan_fnrst_busy(&r));
    CHECK_EQ(wlan_fnrst_step(&r, &o, 5), WLAN_FNRST_FAILED);
}
