/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dpclk_el2.h: EL2 glue of the DP_CLK call (tbsvc_dpclk.h), compiled only with OB_DCPX=1 and TB_SVC_PWR=1. */
#ifndef TBSVC_DPCLK_EL2_H
#define TBSVC_DPCLK_EL2_H

#include "tbsvc_dpclk.h"

/* Pre-launch, from tbsvc_pwr_el2_init (prints allowed): per port 2 and 3 the CFG_BLK base of the ADT atc-phy(port-1) reg row 39 must equal the
 * table's; a port that does not match is refused (one console line) and answers E_HW. Registers TBSVC_CALL_DPCLK. */
void tbsvc_dpclk_el2_init(void);
/* A copy of the state for the debug core's read-only `dcpx` line (counters read without the lock: a torn word at worst). 0 copied, -1 not initialised. */
int tbsvc_dpclk_el2_snapshot(struct tbsvc_dpclk *out);

#endif
