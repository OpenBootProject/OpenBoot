// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* include/vans_regs.h as the driver compiles it: the same _Static_asserts as tests/dbg_host/test_nvme_med.c, plus the offsets obans_start reads
 * the info page at. A change to the layout breaks both builds. */
#include <stddef.h>
#include "dbg_test.h"
#include "vans_regs.h"

_Static_assert(sizeof(struct vans_info) == 96, "vans_info size");
_Static_assert(offsetof(struct vans_info, nsze) == 32, "nsze offset");
_Static_assert(offsetof(struct vans_info, win_first) == 40, "win_first offset");
_Static_assert(offsetof(struct vans_info, win_last) == 48, "win_last offset");
_Static_assert(offsetof(struct vans_info, nguid) == 56, "nguid offset");
_Static_assert(offsetof(struct vans_info, eui64) == 72, "eui64 offset");
_Static_assert(offsetof(struct vans_info, gpt_bak_first) == 80, "gpt_bak_first offset");
_Static_assert(offsetof(struct vans_info, tags) == 12, "tags offset");
_Static_assert(offsetof(struct vans_info, admin_depth) == 24, "admin_depth offset");

TEST(vans_contract_v2_offsets)
{
    const u32 regs[] = {VANS_CAP, VANS_VS, VANS_CC, VANS_CSTS, VANS_AQA, VANS_ASQ, VANS_ACQ, VANS_DB_ACQ, VANS_DB_IOCQ, VANS_BOOT_STATUS,
                        VANS_LINEAR_ASQ_DB, VANS_LINEAR_IOSQ_DB, VANS_GSTAT_BOUNCE, VANS_GSTAT_DXE_WREF, VANS_ORPHAN_MASK,
                        VANS_GSTAT_PAUSE, VANS_GSTAT_RESUME, VANS_GSTAT_WDOG, VANS_INTMS, VANS_INTMC};
    const u32 n = sizeof regs / sizeof regs[0];

    CHECK_EQ(VANS_INFO_VERSION, 3);
    CHECK_EQ(offsetof(struct vans_info, gpt_bak_first), 80);
    CHECK_EQ(sizeof(struct vans_info), 96);
    for (u32 i = 0; i < n; i++) {
        CHECK(regs[i] < VANS_INFO);
        for (u32 j = i + 1; j < n; j++)
            CHECK(regs[i] != regs[j]);
    }
}

TEST(obans_contract_offsets)
{
    CHECK_EQ(VANS_INFO, 0x3F000);
    CHECK_EQ(VANS_LINEAR_ASQ_DB, 0x2490C);
    CHECK_EQ(VANS_LINEAR_IOSQ_DB, 0x24910);
    CHECK_EQ(VANS_DB_ACQ, 0x1004);
    CHECK_EQ(VANS_DB_IOCQ, 0x100C);
    CHECK_EQ(VANS_GSTAT_BOUNCE, 0x3E000);
    CHECK_EQ(VANS_SIZE, 0x40000);
    CHECK(VANS_GUEST_TAGS >= 2 && VANS_GUEST_TAGS <= 32);
}
