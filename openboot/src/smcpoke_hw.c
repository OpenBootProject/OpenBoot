/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The window read of the SMC diagnostic (smcpoke.h), bytes from device memory. Compiled only with CPUPERF_SMC_POKE=1. */
#include "dbg/dbg_config.h"
#ifdef CPUPERF_SMC_POKE
#include "smcpoke.h"
#include "utils.h"

void smcpoke_hw_get(u64 win, u8 *b, u32 n)
{
    for (u32 i = 0; i < n; i++)
        b[i] = read8(win + i);
}
#else
typedef int smcpoke_hw_not_built;
#endif
