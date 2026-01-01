// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* usb_phy2_sequence: exactly the USB2 PHY bring-up of usb_phy_bringup, six stores in order, inside the four offsets of the atc-phy block. */
#include "dbg_test.h"
#include "usb_phy2.h"

struct rec {
    u32 n, off[16], val[16];
    void *ctx;
};

static void wr(void *ctx, u32 off, u32 val)
{
    struct rec *r = ctx;

    if (r->n < 16) {
        r->off[r->n] = off;
        r->val[r->n] = val;
    }
    r->n++;
}

TEST(sequence_is_the_pre_boot_bringup)
{
    struct rec r = {0};
    static const u32 off[] = {0x08, 0x04, 0x04, 0x04, 0x1c, 0x00};
    static const u32 val[] = {0x01c1000f, 3, 2, 0, 0x008c0813, 2};

    usb_phy2_sequence(wr, &r);
    CHECK_EQ(r.n, 6);
    for (u32 i = 0; i < 6; i++) {
        CHECK_EQ(r.off[i], off[i]);
        CHECK_EQ(r.val[i], val[i]);
    }
}
