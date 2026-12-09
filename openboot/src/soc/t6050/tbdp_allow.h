/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbdp_allow.h: the allow-list of the monitor's DP video path (TB_DP_VIDEO=1), see tbdp_allow_t6050.c. Pure. */
#ifndef TBDP_ALLOW_H
#define TBDP_ALLOW_H

#include <stdint.h>
#include "../../tbsvc/tbsvc_allow.h"

extern const struct tbsvc_win tbdp_win_tab[];
extern const struct tbsvc_sub tbdp_sub_tab[];
extern const struct tbsvc_tabs tbdp_tabs;

/* 1 when the three DISPEXT0 PS words allow TBSVC_PRE_DISPX0: SYS and FE ACTUAL 0xf, CPU ACTUAL 0xf or 0x4 (amendment 2026-12-06) */
int tbdp_dispx0_ok(uint32_t sys, uint32_t fe, uint32_t cpu);

/* The check of every access of the DP video path: (1) the default table (tbsvc_tabs_default) for its port-1 hard deny (E_PORT1; its
 * other results are ignored), (2) tbdp_tabs, which must say TBSVC_OK. `state` has TBSVC_NPORTS + 1 entries, indexed by port. */
int tbdp_access_check(const uint16_t *state, uint64_t pa, uint64_t len, unsigned acc, const struct tbsvc_win **hit);

#endif
