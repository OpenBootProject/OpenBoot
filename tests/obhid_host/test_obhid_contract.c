// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "dbg_test.h"
#include "obhid.h"

TEST(test_contract)
{
    CHECK_EQ(sizeof(struct obhid_diag), 112);
    CHECK_EQ(offsetof(struct obhid_diag, inj_touch), 108);
    CHECK_EQ(OBHID_RID_PTPHQA, 5);
    CHECK_EQ(OBHID_VID, 0x4F42);
    CHECK_EQ(OBHID_MB_I2A_RECV0, 0x830);
    CHECK_EQ(OBHID_DC_RX_COUNT, 0x2c);
    CHECK_EQ(OBHID_POLL_MS, 4);
    CHECK_EQ(OBHID_PTP_X_MAX, 7456 + 7924);
    CHECK(OBHID_REPORT_MAX >= 35);
}

/* MTP firmware sensor surface (record units): 30 columns x 520 by 20 rows x 480. */
TEST(test_contract_fw_surface)
{
    CHECK_EQ(OBHID_FW_SURFACE_X, 30 * 520);
    CHECK_EQ(OBHID_FW_SURFACE_Y, 20 * 480);
    CHECK(OBHID_PTP_X_MAX <= OBHID_FW_SURFACE_X);
    CHECK(OBHID_PTP_Y_MAX <= OBHID_FW_SURFACE_Y);
    /* device x origin lies within one column pitch of the surface centre (7456 < 8320) */
    CHECK(OBHID_PTP_X_OFF < OBHID_FW_SURFACE_X / 2 + 520);
    CHECK(OBHID_PTP_Y_TOP <= OBHID_FW_SURFACE_Y);
}
