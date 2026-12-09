/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_pwr_el2.h: EL2 glue of TB_PWR (tbsvc_pwr.h), compiled only with TB_SVC_PWR=1 (Makefile; implies TB_SVC). */
#ifndef TBSVC_PWR_EL2_H
#define TBSVC_PWR_EL2_H

#include "tbsvc_pwr.h"

/* Main core, pre-launch, after the last pre-launch PMGR change (uefi_launch.c, right before the guest starts): builds the port 2 and
 * port 3 tables from the ADT and the PMGR records, prints them (pre-launch prints are allowed) and registers the TB_PWR handler. */
void tbsvc_pwr_el2_init(void);
/* Guest gone (SYSTEM_OFF park, GUEST_RESET_HOLD park, el2_fatal): LSTX hold and ACIO off, bounded waits, one console line. */
void tbsvc_pwr_el2_park(const char *why);
/* `tbsvc table`: the table of port 2 or 3 built now into *out, as init would build it (ADT, PMGR records, PS words read; nothing
 * written, nothing registered). Lets a probe that launches nothing read the tables and the was-on state. Refused (-1, nothing read)
 * once init has run: the ADT's lifetime after the launch is not checked; `tbsvc` shows the init tables then. */
int tbsvc_pwr_el2_table(unsigned port, struct tbp_port *out);
/* A consistent copy for the debug core's read-only `tbsvc` command: 0 = copied, -1 = not initialised or kept changing. */
int tbsvc_pwr_el2_snapshot(struct tbsvc_pwr *out);

/* The TB_PWR lock (a trylock, never spun on): taken by calls that must see the ATC power state unchanged until their last register access (DP_CLK). */
int tbsvc_pwr_el2_trylock(void);
void tbsvc_pwr_el2_unlock(void);

#endif
