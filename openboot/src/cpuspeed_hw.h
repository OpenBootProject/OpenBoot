/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef CPUSPEED_HW_H
#define CPUSPEED_HW_H

#include "types.h"

#define CPUSPEED_HW_CLUSTERS 4U

/* Reads each cluster's PSC word (guarded, read-only) into psc[]; bit N of *valid is set when cluster N was read. See cpuspeed_hw.c. */
void cpuspeed_hw_read(u64 psc[CPUSPEED_HW_CLUSTERS], u32 *valid);

#endif
