/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */

#ifndef __CHICKENS_H__
#define __CHICKENS_H__

#include "types.h"

void init_cpu(void);
/* Every register write of init_cpu() and no printf, for the debug core. */
void init_cpu_noprint(u32 *part, u32 *rev, const char **name);

#endif
