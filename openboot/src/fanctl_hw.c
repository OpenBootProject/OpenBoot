/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The one store of the fan controller (fanctl.h): bytes into the SMC session window, device memory, so the window keeps its width and
 * order. Compiled only with CPUPERF_FANS=1. The window was vetted by smc_window_ok (inside iop-smc-nub, one 16 KiB page). */
#include "dbg/dbg_config.h"
#ifdef CPUPERF_FANS
#include "fanctl.h"
#include "utils.h"

void fanctl_hw_put(u64 win, const u8 *b, u32 n)
{
    if (n == 4) {
        write32(win, (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24);
    } else {
        for (u32 i = 0; i < n; i++)
            write8(win + i, b[i]);
    }
    sysop("dsb sy");
}
#else
typedef int fanctl_hw_not_built;
#endif
