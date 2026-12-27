// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The monitor binding of `power` (dbg_mon.c under SMC_TELEM): the pages come from the mailbox, the clock is the monitor's. The group includes test_mon.c
 * for its fixture; test_mon.c itself, built without the flag, covers the image without the command. */
#include "test_mon.c"
#include "smc_telem.h"

TEST(mon_power_reads_the_page_the_mailbox_names)
{
    static struct smct_page pg;

    start();
    CHECK(strstr(qrcmd_out("power"), "power: not resident"));
    memset(&pg, 0, sizeof pg);
    pg.magic = SMCT_MAGIC;
    pg.version = SMCT_VERSION;
    pg.ts_ms = fake_now / MS + 1;
    pg.flags = SMCT_F_LIVE;
    pg.ch[SMCT_CH_GPU] = 3232;
    pg.valid_mask = 1u << SMCT_CH_GPU;
    fake_mem_map(0x31000000ULL, &pg, sizeof pg);
    mbox.smc_telem = 0x31000000ULL;
    fake_now += 2000 * MS;
    CHECK(strstr(qrcmd_out("power"), "page=live"));
    CHECK(strstr(qrcmd_out("power"), " gpu=50.0C "));
    fake_now += 2000 * MS;
    CHECK(strstr(qrcmd_out("power"), "page=stale"));
    CHECK(strstr(qrcmd_out("power"), " gpu=? "));
    CHECK(strstr(qrcmd_out("power x"), "bad arguments"));
}
