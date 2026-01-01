// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The order and the end state of bringup, teardown and replug, and the bounds on their two waits. */
#include "obusbc_rig.h"

#define ALL 0xffffffffu
#define D OBUSBC_W_DWC3
#define C OBUSBC_W_CONFIG
#define P OBUSBC_W_PIPE
#define H OBUSBC_W_PHY

/* One row per write of the raw host's bring-up, transcribed from the raw sources, as a read-modify-write: v = (v & ~clear) | set. */
static const struct {
    enum obusbc_win win;
    u32 off, clear, set;
} golden[] = {
    /* usb_phy_bringup, openboot/src/usb.c:130-139 (the PMGR power-up before it is not the core's) */
    {H, 0x08, ALL, 0x01c1000f}, {H, 0x04, ALL, 0x3}, {H, 0x04, 0x1, 0}, {H, 0x04, 0x2, 0},
    {H, 0x1c, ALL, 0x008c0813}, {H, 0x00, ALL, 0x2}, {P, 0x0c, ALL, 0x22}, {P, 0x1c, ALL, 0x1}, {P, 0x20, ALL, 0x9332},
    /* host_role, openboot_usb_raw.c:1067 (power_d0 at 1069 is the power block: not the core's) */
    {D, 0xc110, 0x3000, 0x1000},
    /* host_tunables, openboot_usb_raw.c:196-211 */
    {P, 0x44, 0x4, 0x4}, {D, 0xc164, 0x2, 0}, {D, 0xc104, 0x0001ef00, 0x00002f00}, {D, 0xc11c, 0x100, 0},
    {D, 0xc12c, 0x000a07ff, 0x000800c8}, {D, 0xc200, 0x02000100, 0x02000100}, {D, 0xc604, 0x1000, 0},
    {D, 0xc628, 0xff0000ff, 0x06000006}, {D, 0xc62c, 0xff0000ff, 0x08000008}, {D, 0xc680, ALL, 0x6f000006},
    {D, 0xc684, ALL, 0x00060000}, {D, 0xcd40, 0x00ff0000, 0x001e0000}, {C, 0x20, 0xff, 0x1b}, {D, 0xc680, 0x2000, 0},
    {D, 0xc200, 0x40, 0}, {D, 0xc2c0, 0x20000, 0},
    /* reset_dwc3, openboot_usb_raw.c:172-190; CONFIG bit 0x8000 reads clear, so the three writes after the wait run */
    {D, 0xcd38, 0xffff0000, 0x0f800000}, {D, 0xcd38, 0x0000ffff, 0x00000f80}, {D, 0xcd3c, 0xffff0000, 0x0fc00000},
    {D, 0xcd3c, 0x0000ffff, 0x00000fc0}, {D, 0xcd40, 0x00ff0000, 0x00140000}, {D, 0xcd40, 0x0000ff00, 0x00000a00},
    {D, 0xcd40, 0x000000ff, 0x00000010}, {D, 0xc110, 0xfff80000, 0x00680000}, {D, 0xc110, 0, 0x2},
    {D, 0xc200, 0x40, 0}, {D, 0xc2c0, 0x20000, 0}, {D, 0xc110, 0x3000, 0x1000},
    {D, 0xc2c0, 0, 0x20000}, {D, 0xc200, 0, 0x40}, {P, 0x20, 0, 0x8000},
};
#define NGOLDEN (sizeof golden / sizeof golden[0])

TEST(bringup_writes_the_raw_hosts_sequence)
{
    struct rig r, model;
    rig_init(&r);
    rig_init(&model);
    struct obusbc_os os = rig_os(&r);
    struct obusbc_cfg cfg = {0};
    struct obusbc_state st = {0};
    CHECK_EQ(obusbc_bringup(&os, &cfg, &st), OBUSBC_OK);
    CHECK_EQ(st.up, 1);
    CHECK_EQ(r.nwr, NGOLDEN);
    u32 n = 0;
    for (u32 i = 0; i < r.nlog; i++) {
        if (r.log[i].kind != RIG_WR || n == NGOLDEN)
            continue;
        u32 v = (rig_peek(&model, golden[n].win, golden[n].off) & ~golden[n].clear) | golden[n].set;
        rig_poke(&model, golden[n].win, golden[n].off, v);
        CHECK_EQ(r.log[i].win, golden[n].win);
        CHECK_EQ(r.log[i].off, golden[n].off);
        CHECK_EQ(r.log[i].val, v);
        n++;
    }
}

TEST(replug_ends_where_a_fresh_bringup_ends)
{
    struct rig fresh, again;
    struct obusbc_tunable tun[] = {{.win = OBUSBC_W_PHY, .off = 0x10, .mask = 0xff, .val = 0x5a}};
    struct obusbc_cfg cfg = {tun, 1};
    struct obusbc_state a = {0}, b = {0};
    rig_init(&fresh);
    rig_init(&again);
    struct obusbc_os os_fresh = rig_os(&fresh), os_again = rig_os(&again);
    CHECK_EQ(obusbc_bringup(&os_fresh, &cfg, &a), OBUSBC_OK);
    CHECK_EQ(obusbc_replug(&os_again, &cfg, &b), OBUSBC_OK);
    CHECK(rig_same_regs(&fresh, &again));
    CHECK_EQ(b.replugs, 1);
    CHECK_EQ(b.up, 1);
}

TEST(teardown_runs_phy_mux_then_soft_reset_then_assert)
{
    struct rig r;
    rig_init(&r);
    struct obusbc_os os = rig_os(&r);
    struct obusbc_cfg cfg = {0};
    struct obusbc_state st = {.up = 1};
    CHECK_EQ(obusbc_teardown(&os, &cfg, &st), OBUSBC_OK);
    CHECK_EQ(st.up, 0);
    u32 at_mux = 0, at_reset = 0, at_assert = 0;
    for (u32 i = 0; i < r.nlog; i++) {
        if (r.log[i].kind != RIG_WR)
            continue;
        if (r.log[i].win == P && r.log[i].off == 0x0c)
            at_mux = i;
        if (r.log[i].win == D && r.log[i].off == 0xc704 && !at_reset)
            at_reset = i;
        if (r.log[i].win == P && r.log[i].off == 0x1c)
            at_assert = i;
    }
    CHECK(at_mux && at_mux < at_reset && at_reset < at_assert);
}

TEST(a_config_bit_that_never_clears_times_out_in_50_ms)
{
    struct rig r;
    rig_init(&r);
    rig_stick(&r, C, 0, 0x8000);
    struct obusbc_os os = rig_os(&r);
    struct obusbc_cfg cfg = {0};
    struct obusbc_state st = {0};
    CHECK_EQ(obusbc_bringup(&os, &cfg, &st), OBUSBC_ERR_TIMEOUT);
    CHECK(r.delay_us <= OBUSBC_CONFIG_WAIT_MS * 1000u + 1000u);
    CHECK(r.nwr <= 64);
    CHECK_EQ(st.up, 0);
}

TEST(a_soft_reset_that_never_clears_times_out_within_its_bound)
{
    struct rig r;
    rig_init(&r);
    rig_stick(&r, D, 0xc704, 1u << 30);
    struct obusbc_os os = rig_os(&r);
    struct obusbc_cfg cfg = {0};
    struct obusbc_state st = {.up = 1};
    CHECK_EQ(obusbc_teardown(&os, &cfg, &st), OBUSBC_ERR_TIMEOUT);
    CHECK(r.delay_us <= OBUSBC_SOFTRESET_US + 1000u);
    CHECK(r.nwr <= 64);
    CHECK_EQ(st.up, 1); /* a failed step leaves up as it was */
}
