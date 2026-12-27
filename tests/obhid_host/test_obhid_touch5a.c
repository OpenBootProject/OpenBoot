// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "dbg_test.h"
#include "obhid.h"
#include "obhid_touch5a.h"
#include "touch5a.h"

static int s16at(const uint8_t *p) { return (int16_t)(p[0] | p[1] << 8); }

TEST(test_touch5a_one_finger)
{
    uint8_t o[T5A_OUT_MAX];

    CHECK_EQ(touch5a_to_75(t5_click, sizeof(t5_click), o), 68);
    CHECK_EQ(o[0], 0x75);
    CHECK_EQ(o[22], 1);
    CHECK_EQ(o[23], 1);                 /* the button item */
    CHECK_EQ(o[38], 0x0b);
    CHECK_EQ(o[39], 4);
    CHECK_EQ(s16at(o + 42), 2201);      /* 22011.25 um */
    CHECK_EQ(s16at(o + 44), 5192);      /* 51920.58 um */
    CHECK_EQ(s16at(o + 50), 964);       /* major axis 9647 um */
    CHECK_EQ(s16at(o + 64), 434);       /* pressure 434.9 */
    CHECK(s16at(o + 56) != 0);          /* what the menu reads as "finger down" */
}

TEST(test_touch5a_negative_and_lift)
{
    uint8_t o[T5A_OUT_MAX];

    CHECK_EQ(touch5a_to_75(t5_none, sizeof(t5_none), o), 38);
    CHECK_EQ(o[22], 0);
    CHECK_EQ(touch5a_to_75(t5_up, sizeof(t5_up), o), 68);
    CHECK_EQ(o[39], 5);
    CHECK_EQ(o[23], 0);
    CHECK_EQ(s16at(o + 48), -8073);     /* speed -80730 um/s */
    CHECK_EQ(touch5a_to_75(t5_two, sizeof(t5_two), o), 98);
    CHECK_EQ(o[22], 2);
    CHECK_EQ(o[39], 7);
    CHECK_EQ(s16at(o + 56), 0);         /* the lifted contact is not "down" */
    CHECK_EQ(o[69], 3);
}

TEST(test_touch5a_malformed)
{
    uint8_t o[T5A_OUT_MAX], b[sizeof(t5_click)];

    for (unsigned n = 0; n < sizeof(t5_click); n++)   /* every cut: no read past the end, never a bogus contact */
        if (n < 31 + 22 + 56)
            CHECK_EQ(touch5a_to_75(t5_click, n, o), 0);
    memcpy(b, t5_click, sizeof(b));
    b[31 + 22] = 200;                                 /* more contacts than the item holds */
    CHECK_EQ(touch5a_to_75(b, sizeof(b), o), 0);
    memcpy(b, t5_click, sizeof(b));
    memset(b + 31 + 22 + 8 + 4, 0xff, 44);            /* NaNs saturate */
    CHECK_EQ(touch5a_to_75(b, sizeof(b), o), 68);
    CHECK_EQ(s16at(o + 42), -32768);
}

TEST(test_touch5a_reaches_the_report)
{
    static struct obhid_core c;
    static const struct obhid_io io;
    uint8_t pl[8 + sizeof(t5_down)] = {0}, set[2] = {OBHID_RID_INPUT_MODE, 3};
    uint32_t before;

    obhid_core_init(&c, &io, OBHID_COL_KBD | OBHID_COL_PTP, 0);
    CHECK_EQ(obhid_core_feature_set(&c, set, 2), 0);
    pl[2] = sizeof(t5_down);
    memcpy(pl + 8, t5_down, sizeof(t5_down));
    before = c.diag.rep_other;
    obhid_core_route(&c, 1, pl, sizeof(pl));   /* any other board: not a touch frame */
    CHECK_EQ(c.diag.rep_touch, 0);
    CHECK_EQ(c.diag.rep_other, before + 1);
    before = c.diag.rep_other;
    c.diag.rec_flags = OBHID_CLAIM_F_TOUCH_5A;   /* the M5 Max */
    obhid_core_route(&c, 1, pl, sizeof(pl));
    CHECK_EQ(c.diag.rep_touch, 1);
    CHECK_EQ(c.diag.rep_other, before);
    CHECK_EQ(c.ptp.ndown, 1);
}
