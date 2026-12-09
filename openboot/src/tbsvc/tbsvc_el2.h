/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* tbsvc_el2.h: EL2 glue of the TB service, compiled only with TB_SVC=1 (Makefile). */
#ifndef TBSVC_EL2_H
#define TBSVC_EL2_H

#include <stdint.h>
#include "tbsvc.h"

/* The one service instance of this EL2 (platform code: the pure core in tbsvc.c has no globals). */
struct tbsvc *tbsvc_el2_instance(void);

/* Handle one TB HVC on the calling vCPU. `x` is the guest's saved x0..x4: x[0] = FID (must satisfy tbsvc_fid_is_ours),
 * x[1..4] arguments. On return x[0] = status, x[1..3] = results. Runs only from the guest's HVC; no timer, no wait. */
void tbsvc_el2_hvc(uint64_t *x);

#endif
