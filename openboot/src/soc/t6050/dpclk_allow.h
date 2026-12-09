/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dpclk_allow.h: the allow-list of the EL2 DP_CLK call (TB_SVC call 7), see dpclk_allow_t6050.c. Pure. */
#ifndef DPCLK_ALLOW_H
#define DPCLK_ALLOW_H

#include <stdint.h>
#include "../../tbsvc/tbsvc_allow.h"

extern const struct tbsvc_win dpclk_win_tab[];
extern const struct tbsvc_sub dpclk_sub_tab[];
extern const struct tbsvc_tabs dpclk_tabs;

/* The check of every access of the DP_CLK call (always by EL2): (1) the default table (tbsvc_tabs_default) for its port-1 hard deny
 * (E_PORT1; E_INVAL as is; its other results are ignored), (2) dpclk_tabs, which must say TBSVC_OK. `state` has TBSVC_NPORTS + 1
 * entries, indexed by port. */
int dpclk_access_check(const uint16_t *state, uint64_t pa, uint64_t len, unsigned acc, const struct tbsvc_win **hit);

#endif
