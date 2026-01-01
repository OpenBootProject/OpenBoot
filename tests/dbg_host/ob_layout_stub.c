// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The M5 Pro layout for host binaries that have no dbg_test_main.c (rsp_pty): the values the firmware used to hold as literals (j716s_layout.h). */
#include "j716s_layout.h"
#include "ob_layout.h"

struct ob_layout ob_layout = {
    .state = OB_LAYOUT_READY,
    .lifeline_log_base = M5_LIFELINE_LOG_BASE,
    .dbg_base = M5_DBG_REGION_BASE,
    .fd_base = M5_FD_BASE_DEFAULT,
    .dram_base = M5_DRAM_BASE,
    .dram_end = M5_DRAM_END,
    .dram_source = 1,
    .fd_source = OB_FD_FROM_HEADER,
};
