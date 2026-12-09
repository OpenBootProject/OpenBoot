/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* dcpx_allow.h: the allow-list of the EL2 dcpext sessions (OB_DCPX=1), see dcpx_allow_t6050.c. Pure. */
#ifndef DCPX_ALLOW_H
#define DCPX_ALLOW_H

#include <stdint.h>
#include "../../tbsvc/tbsvc_allow.h"

#define DCPX_ALLOW_NINST 4u

extern const struct tbsvc_win dcpx_win_tab[];
extern const struct tbsvc_sub dcpx_sub_tab[];
extern const struct tbsvc_tabs dcpx_tabs;

/* the register blocks of dcpext<n> as the table has them: ASC (reg[0]), dart-dcpext<n> and dart-dispext<n> (reg[0] each), and the PMGR SYS and
 * FE PS words of DISPEXT<n> (read only) */
struct dcpx_allow_inst {
	uint64_t asc, dart_dcp, dart_disp;
	uint64_t ps_sys, ps_fe;
};

/* NULL for n >= DCPX_ALLOW_NINST */
const struct dcpx_allow_inst *dcpx_allow_inst(unsigned n);

/* 1 when the three bases the ADT gave are the table's for instance n; 0 refuses the session (a different SoC or a moved block) */
int dcpx_allow_adt_ok(unsigned n, uint64_t asc, uint64_t dart_dcp, uint64_t dart_disp);

/* The check of every access of a dcpext session: (1) the default table (tbsvc_tabs_default) for its port-1 hard deny (its other results
 * are ignored), (2) dcpx_tabs, which must say TBSVC_OK. */
int dcpx_access_check(uint64_t pa, uint64_t len, unsigned acc, const struct tbsvc_win **hit);

#endif
