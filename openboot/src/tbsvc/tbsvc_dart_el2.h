/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_dart_el2.h: EL2 glue of TB_DART (TB_SVC_PWR=1 + USBPT=1): the doorbell table, the TTBR values, the handler registration. */
#ifndef TBSVC_DART_EL2_H
#define TBSVC_DART_EL2_H

#include "tbsvc_dart.h"

/* Pre-launch, after el2_usbpt_build (prints allowed). Without the guest identity table nothing is registered and TB_DART answers NOSYS. */
void tbsvc_dart_el2_init(void);

/* Per TB port (2 = dart-apciec1, 3 = dart-apciec2; any other port: nothing / NULL / 0).
 * The launch code took the port's DART page and the tables out of the guest's stage 2 (tbsvc_rc_el2_isolate): INSTALL from the guest is allowed from here. */
void tbsvc_dart_el2_set_isolated(unsigned port, int on);
/* The configuration the port's TB_DART runs with, NULL when it is off (the page-0 trap needs its bound SIDs). */
const struct tbdart_cfg *tbsvc_dart_el2_cfg(unsigned port);
/* The doorbell table's range and the port's DART register base (0 when off): the launch check proves them unmapped. */
void tbsvc_dart_el2_ranges(unsigned port, uint64_t *dart_base, uint64_t *door, uint64_t *door_bytes);

#endif
